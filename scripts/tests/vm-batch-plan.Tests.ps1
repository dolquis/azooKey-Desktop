Describe "VM batch plan and start inputs (vm-batch-runner-design.md 3 and 8.3)" {
  BeforeAll {
    $repoRoot = (Resolve-Path (Join-Path (Join-Path $PSScriptRoot "..") "..")).Path
    . (Join-Path $repoRoot "scripts\vm-batch-plan.ps1")
    . (Join-Path $PSScriptRoot "fixtures\vm-batch-synthetic.ps1")

    function Get-PlanError {
      param([string]$Name, [object[]]$Case, [System.Collections.IDictionary]$Change = @{})
      $path = Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "$Name.json") -Case $Case -Change $Change
      try {
        Read-VmBatchPlan -Path $path | Out-Null
      } catch {
        return $_.Exception.Message
      }
      return ""
    }
  }

  Context "word lists" {
    It "takes as plan targets exactly the definitions the package runs" {
      $bundled = @(Get-ChildItem -Path (Join-Path $repoRoot "compat-test\targets") -Filter "*.json" -File |
          ForEach-Object { $_.BaseName } | Sort-Object)

      (@(Get-VmBatchTarget) | Sort-Object) -join "," | Should -Be ($bundled -join ",")
    }

    It "has every compat case of the runner with its requires_baseline value" {
      $expected = @{}
      foreach ($file in Get-ChildItem -Path (Join-Path $repoRoot "compat-test\cases") -Filter "C*.cpp") {
        $source = Get-Content -Raw -LiteralPath $file.FullName
        $id = [regex]::Match($source, '"(C-\d{3})"').Groups[1].Value
        $expected[$id] = -not [regex]::IsMatch($source, '(?m)^\s*false,\s*\r?\n\s*\};')
      }
      $listed = Get-VmBatchCompatCase

      (@($listed.Keys) | Sort-Object) -join "," | Should -Be ((@($expected.Keys) | Sort-Object) -join ",")
      foreach ($id in $expected.Keys) {
        "$id=$($listed[$id].RequiresBaseline)" | Should -Be "$id=$($expected[$id])"
      }
      @($listed.Keys | Where-Object { -not $listed[$_].RequiresBaseline }) -join "," | Should -Be "C-001,C-011"
    }

    It "keeps the reason word that decides blocked in step with the runner" {
      $sources = Get-ChildItem -Path (Join-Path $repoRoot "compat-test\runner") -Filter "*.cpp" |
        ForEach-Object { Get-Content -Raw -LiteralPath $_.FullName }

      ($sources -join "`n") | Should -BeLike "*`"baseline-case-excluded`"*"
    }

    It "lists every reason word that the compat cases and the runner write" {
      # Literals that are test data, statuses, or names, not reason_code values.
      $notReason = @("azookey-clipboard-test", "azookey-shortcut-test", "failing-skip", "post-failure",
        "typed-ascii", "configured-path", "search-path", "app-paths")
      $files = @(
        foreach ($folder in @("compat-test\cases", "compat-test\runner")) {
          Get-ChildItem -Path (Join-Path $repoRoot $folder) -File | Where-Object { $_.Extension -in ".cpp", ".h" }
        })
      $unlisted = @(
        foreach ($file in $files) {
          $source = Get-Content -Raw -LiteralPath $file.FullName
          foreach ($match in [regex]::Matches($source, '"([a-z][a-z0-9]*(?:-[a-z0-9]+)+)"')) {
            $word = $match.Groups[1].Value
            if ($notReason -cnotcontains $word -and @(Get-VmBatchReasonWord) -cnotcontains $word) { $word }
          }
        })

      ($unlisted | Sort-Object -Unique) -join "," | Should -Be ""
    }

    It "lists the check IDs of azookey_diag" {
      $source = Get-Content -Raw -LiteralPath (Join-Path $repoRoot "diagnostics\Diagnostics.cpp")
      $ids = @([regex]::Matches($source, 'AddCheck\(report, "(D-\d{3})"') |
          ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)

      (Get-VmBatchDiagCheckId) -join "," | Should -Be ($ids -join ",")
    }

    It "keeps each reason word unique and in the shape of the evidence contract" {
      $words = @(Get-VmBatchReasonWord)

      @($words | Where-Object { $_ -cnotmatch "\A[a-z][a-z0-9_-]{0,63}\z" }).Count | Should -Be 0
      @($words | Sort-Object -Unique).Count | Should -Be $words.Count
    }

    It "replaces a word that is not listed" {
      ConvertTo-VmBatchReasonWord -Reason "focus-lost" | Should -Be "focus-lost"
      ConvertTo-VmBatchReasonWord -Reason "C:\Users\someone\file" | Should -Be "unlisted-reason"
      ConvertTo-VmBatchReasonWord -Reason $null | Should -Be "unlisted-reason"
    }
  }

  Context "a valid plan" {
    It "accepts the pilot cases and keeps their order" {
      $path = Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "pilot.json")

      $plan = Read-VmBatchPlan -Path $path

      ($plan.Cases | ForEach-Object { $_.Id }) -join "," |
        Should -Be "diag,scenario.nihongo,C-001,C-002,C-003,C-012"
      $plan.HasScenario | Should -Be $true
      $plan.Cases[1].Expected | Should -Be $VmBatchSyntheticWord
      $plan.Sha256 | Should -Be (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    }

    It "accepts side effects with an order and a cleanup, a human case, and a fixture" {
      $path = Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "effects.json") -Case @(
        (Get-VmBatchSyntheticCase -Id "C-011" -Change @{
            side_effects = @("clipboard"); order = "last"; cleanup = "the case restores the clipboard"
          }),
        (Get-VmBatchSyntheticCase -Id "human.candidate-window"),
        (Get-VmBatchSyntheticCase -Id "C-002" -Change @{
            fixture = @{ path = "fixtures/a.txt"; sha256 = $VmBatchSyntheticSha }
          }))

      $plan = Read-VmBatchPlan -Path $path

      $plan.Cases[2].Fixture.Path | Should -Be (Join-Path $TestDrive "fixtures/a.txt")
      $plan.HasScenario | Should -Be $false
    }
  }

  Context "refused plans (design 3.2)" {
    It "refuses a case that stops the Host, naming that reason" {
      foreach ($id in @("C-010", "C-013")) {
        $message = Get-PlanError -Name "host-$id" -Case @($id)

        $message | Should -BeLike "*'$id': it stops the Inference Host*"
        $message | Should -Not -BeLike "*not in the list*"
      }
    }

    It "refuses side effects without an order or a cleanup" {
      $message = Get-PlanError -Name "effects-none" -Case @(
        (Get-VmBatchSyntheticCase -Id "C-002" -Change @{ side_effects = @("settings") }))
      $message | Should -BeLike "*so 'order' must be written*"
      $message | Should -BeLike "*so 'cleanup' must be written*"

      $blank = Get-PlanError -Name "effects-blank" -Case @(
        (Get-VmBatchSyntheticCase -Id "C-002" -Change @{
            side_effects = @("display_scale"); order = "  "; cleanup = "restore"
          }))
      $blank | Should -BeLike "*'order' must be a non-blank single line*"
    }

    It "refuses a case that hides its known side effect" {
      Get-PlanError -Name "clipboard" -Case @("C-011") | Should -BeLike "*'clipboard' side effect*"
    }

    It "refuses an expected string that is not listed, without echoing it" {
      $message = Get-PlanError -Name "expected" -Case @(
        (Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ expected = "private-sentence" }))

      $message | Should -BeLike "*not one of the synthetic strings*"
      $message | Should -Not -BeLike "*private-sentence*"
    }

    It "refuses a duplicated ID" {
      Get-PlanError -Name "duplicate" -Case @("C-002", "C-002") | Should -BeLike "*appears more than once*"
    }

    It "refuses an ID that does not fit the evidence contract" {
      foreach ($id in @("1abc", "C-002 x", ("a" * 65), "C-002`n")) {
        $case = Get-VmBatchSyntheticCase -Id "C-002" -Change @{ id = $id }
        Get-PlanError -Name "shape" -Case @($case) | Should -BeLike "*does not match the evidence contract*"
      }
    }

    It "refuses an ID that is not in the list" {
      foreach ($pair in @(
          @("C-020", "compat"), @("c-002", "compat"), @("scenario.other", "scenario"),
          @("human.gate-verdict", "human"), @("diag.D-001", "diag"), @("C-002", "diag"))) {
        $case = Get-VmBatchSyntheticCase -Id "C-002" -Change @{ id = $pair[0]; kind = $pair[1] }
        if ($pair[1] -eq "scenario") {
          $case.keys = "a"; $case.expected = $VmBatchSyntheticWord; $case.tip_events = @("input_gate")
        }
        Get-PlanError -Name "unlisted" -Case @($case) | Should -BeLike "*not in the list*"
      }
    }

    It "refuses unknown and missing keys" {
      $extra = Get-VmBatchSyntheticCase -Id "C-002" -Change @{ time_limit = 5 }
      Get-PlanError -Name "extra" -Case @($extra) | Should -BeLike "*unknown key*"

      $missing = Get-VmBatchSyntheticCase -Id "C-002"
      $missing.Remove("time_limit_seconds")
      Get-PlanError -Name "missing" -Case @($missing) | Should -BeLike "*'time_limit_seconds' is missing*"

      Get-PlanError -Name "top" -Case @("C-002") -Change @{ notes = "x" } | Should -BeLike "*plan: unknown key*"
    }

    It "refuses bad values" {
      $checks = @(
        @(@{ time_limit_seconds = 0 }, "*time_limit_seconds*"),
        @(@{ time_limit_seconds = "300" }, "*time_limit_seconds*"),
        @(@{ kind = "shell" }, "*'kind' must be*"),
        @(@{ side_effects = @("registry") }, "*'side_effects' must be*"),
        @(@{ fixture = @{ path = "..\a.txt"; sha256 = $VmBatchSyntheticSha } }, "*fixture path*"),
        @(@{ fixture = @{ path = "\\server\share\a.txt"; sha256 = $VmBatchSyntheticSha } }, "*fixture path*"),
        @(@{ fixture = @{ path = "C:\a\*.txt"; sha256 = $VmBatchSyntheticSha } }, "*fixture path*"),
        @(@{ fixture = @{ path = "a.txt"; sha256 = "abc" } }, "*fixture SHA-256*"))
      foreach ($check in $checks) {
        $case = Get-VmBatchSyntheticCase -Id "C-002" -Change $check[0]
        Get-PlanError -Name "value" -Case @($case) | Should -BeLike $check[1]
      }
      Get-PlanError -Name "version" -Case @("C-002") -Change @{ schema_version = 2 } |
        Should -BeLike "*'schema_version' must be 1*"
      Get-PlanError -Name "target" -Case @("C-002") -Change @{ target = "word" } | Should -BeLike "*'target'*"
      Get-PlanError -Name "gates" -Case @("C-002") -Change @{ gates = @("gate one") } | Should -BeLike "*'gates'*"
      Get-PlanError -Name "empty" -Case @() | Should -BeLike "*1 to 200 cases*"
    }

    It "refuses a machine_ref that the evidence checker would read as unknown" {
      foreach ($word in @("unknown", "Unknown-vm", "vm_unknown", "tbd", "TBD", "na", "N-A", "not-available",
          "notknown", "null", "unavailable", "undefined", "unspecified")) {
        $path = Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "plan.json") -Change @{ machine_ref = $word }
        { Read-VmBatchPlan -Path $path } | Should -Throw -ExpectedMessage "*word for unknown*"
      }
      foreach ($word in @("vm-reference-1", "banana", "nas-1", "unknowns")) {
        $path = Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "plan.json") -Change @{ machine_ref = $word }
        { Read-VmBatchPlan -Path $path } | Should -Not -Throw
      }
    }

    It "refuses scenario keys that are not key names, and missing TIP events" {
      foreach ($keys in @("", "a `"b`"", "a;b", "Ctrl+Ctrl+Shift+Alt+a", "VK_ZZ")) {
        $case = Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ keys = $keys }
        Get-PlanError -Name "keys" -Case @($case) | Should -BeLike "*key sequence*"
      }
      $events = Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ tip_events = @() }
      Get-PlanError -Name "events" -Case @($events) | Should -BeLike "*'tip_events'*"
    }

    It "refuses a value that differs only by a character a culture comparison ignores" {
      $mark = [string][char]0x00AD
      $scenario = @{
        expected = (Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ expected = $VmBatchSyntheticWord + $mark })
        kind = (Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ kind = "scenario$mark" })
        key = (Get-VmBatchSyntheticCase -Id "C-002" -Change @{ "order$mark" = "x" })
        effect = (Get-VmBatchSyntheticCase -Id "C-011" -Change @{
            side_effects = @("clipboard$mark"); order = "last"; cleanup = "restored"
          })
      }
      foreach ($name in $scenario.Keys) {
        "$name $(Get-PlanError -Name "ignored-$name" -Case @($scenario[$name]))" |
          Should -BeLike "$name The plan was refused.*"
      }
      Get-PlanError -Name "ignored-target" -Case @("C-002") -Change @{ target = "notepad$mark" } |
        Should -BeLike "*'target' must be one of*"
      ConvertTo-VmBatchReasonWord -Reason "focus-lost$mark" | Should -Be "unlisted-reason"
    }

    It "refuses a key sequence that compat_test would refuse" {
      $refused = @("Ctrl+Ctrl+a", "Shift+Alt+shift+F1", "VK_00", "VK_07", "VK_FF", ([string][char]0x212A))
      $index = 0
      foreach ($keys in $refused) {
        $index++
        $case = Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ keys = $keys }
        "$index $(Get-PlanError -Name "refused-keys-$index" -Case @($case))" | Should -BeLike "$index *'keys'*"
      }
      $case = Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ keys = "vk_08 VK_FE Ctrl+Shift+Alt+f12" }
      Get-PlanError -Name "accepted-keys" -Case @($case) | Should -Be ""
    }

    It "refuses a repeated key, whose first value would stay in the copy of the plan" {
      $path = Write-VmBatchSyntheticPlan -Path (Join-Path $TestDrive "repeated.json") -Case @("C-002")
      $text = [System.IO.File]::ReadAllText($path)
      $rows = @(
        @('"target":', '"target": "edge", "target":'),
        @('"target":', '"\u0074arget": "edge", "target":'),
        @('"id":', '"id": "C-003", "id":'))
      foreach ($row in $rows) {
        [System.IO.File]::WriteAllText($path, $text.Replace($row[0], $row[1]))
        { Read-VmBatchPlan -Path $path } | Should -Throw -ExpectedMessage "*a key is repeated*"
      }
      # What only a lenient parser reads cannot be checked for repeated keys.
      [System.IO.File]::WriteAllText($path, $text.Replace('"target":', '/* x */ "target":'))
      { Read-VmBatchPlan -Path $path } | Should -Throw -ExpectedMessage "*not a UTF-8 JSON object*"
    }

    It "refuses an array of one value where a value is expected, and a null case" {
      Get-PlanError -Name "target-array" -Case @("C-002") -Change @{ target = @("notepad") } |
        Should -BeLike "*'target' must be one of*"
      $case = Get-VmBatchSyntheticCase -Id "scenario.nihongo" -Change @{ kind = @("scenario") }
      Get-PlanError -Name "kind-array" -Case @($case) | Should -BeLike "*'kind' must be*"
      Get-PlanError -Name "null-case" -Change @{ cases = @($null) } -Case @("C-002") |
        Should -BeLike "*cases?0?: not an object*"
    }

    It "refuses a file that is not a JSON object, or is missing" {
      $path = Join-Path $TestDrive "array.json"
      "[{}]" | Set-Content -LiteralPath $path -Encoding ASCII
      { Read-VmBatchPlan -Path $path } | Should -Throw -ExpectedMessage "*not a UTF-8 JSON object*"
      { Read-VmBatchPlan -Path (Join-Path $TestDrive "none.json") } | Should -Throw -ExpectedMessage "*not found*"
    }
  }

  Context "start inputs (design 3.1)" {
    BeforeAll {
      function Get-ValidInput {
        $password = New-Object System.Security.SecureString
        return @{
          VMName = "verify-vm"; VMId = $VmBatchSyntheticVMId.ToUpperInvariant()
          PackagePath = "C:\packages\verify.zip"; PackageSha256 = $VmBatchSyntheticSha
          CheckpointName = "pre-run"; PlanPath = "plan.json"
          Credential = New-Object System.Management.Automation.PSCredential("tester", $password)
        }
      }
    }

    BeforeEach {
      $script:valid = Get-ValidInput
    }

    It "accepts complete inputs" {
      $inputs = Assert-VmBatchStartInput @valid

      $inputs.VMId | Should -Be $VmBatchSyntheticVMId
    }

    It "requires each input" {
      foreach ($name in @("VMName", "VMId", "PackagePath", "PackageSha256", "CheckpointName", "PlanPath",
          "Credential")) {
        $partial = $valid.Clone()
        $partial.Remove($name)
        { Assert-VmBatchStartInput @partial } | Should -Throw -ExpectedMessage "*-$name is required*"
      }
    }

    It "refuses wildcard names that could select another VM or checkpoint" {
      foreach ($name in @("VMName", "CheckpointName")) {
        $wild = $valid.Clone()
        $wild[$name] = "verify-*"
        { Assert-VmBatchStartInput @wild } | Should -Throw -ExpectedMessage "*-$name*wildcard*"
      }
    }

    It "requires a well-formed run ID to resume, and none to start" {
      { Assert-VmBatchStartInput @valid -Resume } | Should -Throw -ExpectedMessage "*-RunId is required*"
      { Assert-VmBatchStartInput @valid -Resume -RunId "vm-20260101-..\x" } |
        Should -Throw -ExpectedMessage "*-RunId is required*"
      { Assert-VmBatchStartInput @valid -RunId (Get-VmBatchNextRunId) } |
        Should -Throw -ExpectedMessage "*only to a resume*"
      (Assert-VmBatchStartInput @valid -Resume -RunId "vm-20260101-0000abcd").RunId |
        Should -Be "vm-20260101-0000abcd"
    }

    It "makes run IDs of the documented shape" {
      Get-VmBatchNextRunId | Should -Match "\Avm-[0-9]{8}-[0-9a-f]{8}\z"
      Test-VmBatchRunId -RunId "vm-20260101-0000abcd`n" | Should -Be $false
    }
  }
}
