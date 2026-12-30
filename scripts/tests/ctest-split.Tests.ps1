#requires -Version 7.0

Describe "CTest split of the windows-build job" {
  BeforeAll {
    $script:checker = Join-Path (Join-Path $PSScriptRoot "..") "check-ctest-split.ps1"

    # LANGUAGES NONE: configuring needs no compiler, and nothing is built.
    function Initialize-BuildTree {
      param([string]$ExtraCMake = "")

      $source = Join-Path $TestDrive ([Guid]::NewGuid().ToString("N"))
      New-Item -ItemType Directory -Path (Join-Path $source "tsf-tip") | Out-Null
      @"
cmake_minimum_required(VERSION 3.25)
project(ctest_split_fixture LANGUAGES NONE)
option(AZOOKEY_BUILD_TSF_TIP "" ON)
enable_testing()
add_test(NAME core_test COMMAND cmake -E true)
if(AZOOKEY_BUILD_TSF_TIP)
  add_subdirectory(tsf-tip)
endif()
$ExtraCMake
"@ | Set-Content -LiteralPath (Join-Path $source "CMakeLists.txt")
      "add_test(NAME tip_test COMMAND cmake -E true)" |
        Set-Content -LiteralPath (Join-Path $source "tsf-tip/CMakeLists.txt")

      $build = Join-Path $source "build"
      cmake -G Ninja -S $source -B $build | Out-Null
      $LASTEXITCODE | Should -Be 0
      return $build
    }
  }

  It "accepts parts that cover every test once" {
    $build = Initialize-BuildTree
    { & $script:checker -BuildDirectory $build } | Should -Not -Throw
  }

  It "rejects a test outside tsf-tip that needs the TIP" {
    $build = Initialize-BuildTree -ExtraCMake @"
if(AZOOKEY_BUILD_TSF_TIP)
  add_test(NAME orphan_test COMMAND cmake -E true)
endif()
"@
    { & $script:checker -BuildDirectory $build } | Should -Throw "*orphan_test: runs in neither part*"
  }

  It "rejects a test that both parts run" {
    $build = Initialize-BuildTree -ExtraCMake @"
if(NOT AZOOKEY_BUILD_TSF_TIP)
  add_test(NAME tip_test COMMAND cmake -E true)
endif()
"@
    { & $script:checker -BuildDirectory $build } | Should -Throw "*tip_test: runs more often than*"
  }
}
