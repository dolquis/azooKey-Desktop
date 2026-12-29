#include <Windows.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/ipc/Json.h"
#include "cases/HostHangWatchdog.h"
#include "runner/CaseSelection.h"
#include "runner/CaseSupport.h"
#include "runner/ClipboardIsolation.h"
#include "runner/EditorFocus.h"
#include "runner/ReadObservation.h"
#include "runner/ReportWriter.h"
#include "runner/Scenario.h"
#include "runner/ScreenshotCapture.h"
#include "runner/TargetConfigLoader.h"
#include "runner/WindowOwnership.h"

namespace azookey::compat_test {
namespace {

TEST(HostHangWatchdogTest, ParentExitAndTimeoutRequireTheSameReleasePath) {
  using host_hang::ClassifyWake;
  using host_hang::WakeReason;
  EXPECT_EQ(ClassifyWake(WAIT_OBJECT_0), WakeReason::Release);
  EXPECT_EQ(ClassifyWake(WAIT_OBJECT_0 + 1), WakeReason::ParentExited);
  EXPECT_EQ(ClassifyWake(WAIT_TIMEOUT), WakeReason::Deadline);
  EXPECT_EQ(ClassifyWake(WAIT_FAILED), WakeReason::Error);
}

TEST(HostHangWatchdogTest, DeadlineExitMeansResumedButExpired) {
  using host_hang::ClassifyResumeExitCode;
  using host_hang::ResumeResult;
  EXPECT_EQ(ClassifyResumeExitCode(0), ResumeResult::ReleasedByRequest);
  EXPECT_EQ(ClassifyResumeExitCode(5), ResumeResult::ResumedByWatchdog);
  EXPECT_EQ(ClassifyResumeExitCode(3), ResumeResult::Failed);
}

TEST(HostHangWatchdogTest, PartialSuspendAndRetryNeverResumeTheSameThreadTwice) {
  host_hang::SuspensionLedger ledger(3);
  EXPECT_TRUE(ledger.MarkSuspended(0));
  EXPECT_TRUE(ledger.MarkSuspended(1));
  EXPECT_FALSE(ledger.MarkSuspended(1));
  // Thread 2 failed before SuspendThread succeeded and must not be resumed.
  EXPECT_FALSE(ledger.NeedsResume(2));
  EXPECT_FALSE(ledger.AllResumed());
  EXPECT_TRUE(ledger.MarkResumed(1));
  EXPECT_FALSE(ledger.MarkResumed(1));
  // A failed ResumeThread leaves the entry pending for a later retry.
  EXPECT_TRUE(ledger.NeedsResume(0));
  EXPECT_TRUE(ledger.MarkResumed(0));
  EXPECT_TRUE(ledger.AllResumed());
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void WriteFile(const std::filesystem::path& path, std::string_view contents) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!stream) throw std::runtime_error("failed to write test file");
}

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    wchar_t root[MAX_PATH]{};
    GetTempPathW(MAX_PATH, root);
    path_ = std::filesystem::path(root) /
            ("azookey-compat-test-" + std::to_string(GetCurrentProcessId()) + "-" +
             std::to_string(GetTickCount64()));
    std::filesystem::create_directories(path_);
  }
  ~TemporaryDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

constexpr std::string_view kTargetConfigJson = R"json({
  "id": "test-target",
  "display_name": "Test target",
  "app_id": "Test.App",
  "automation_level": "full",
  "launch": {
    "executable": "test.exe",
    "close_grace_period_ms": 5000,
    "temporary_document": {
      "extension": ".html",
      "contents": "<textarea aria-label=\"compat editor\"></textarea>"
    }
  },
  "window": {
    "class": "TestWindow",
    "edit_control_class": "TestEditor",
    "editor_control_type": "edit",
    "editor_name": "compat editor",
    "candidate_window_class": "CandidateWindow"
  },
  "cases": ["C-001"],
  "workarounds": {
    "require_new_window": false,
    "use_temporary_document": false,
    "allow_reused_window_for_temporary_document": true
  }
})json";

std::optional<TargetConfig> LoadTargetConfigText(std::string_view contents) {
  TemporaryDirectory temp;
  const auto path = temp.path() / "target.json";
  WriteFile(path, contents);
  return LoadTargetConfig(path);
}

class FakeClipboardAccess final : public ClipboardAccess {
 public:
  bool Backup() override {
    calls.push_back("backup");
    return backup_succeeds;
  }
  bool ReplaceWithDeterministicText(std::wstring_view text) override {
    calls.push_back("replace");
    replacement.assign(text);
    return replacement_succeeds;
  }
  bool Restore() override {
    calls.push_back("restore");
    restored = restore_succeeds;
    return restore_succeeds;
  }

  std::vector<std::string> calls;
  std::wstring replacement;
  bool backup_succeeds{true};
  bool replacement_succeeds{true};
  bool restore_succeeds{true};
  bool restored{false};
};

TEST(C002BackspaceObservationTest, AcceptsExpectedTransitionsForBothBatchModes) {
  EXPECT_TRUE(IsExpectedC002BackspaceTransition(C002BackspaceScenario::kBefore,
                                                C002BackspaceScenario::kExpectedAfter[0]));
  EXPECT_TRUE(IsExpectedC002BackspaceTransition(C002BackspaceScenario::kBefore,
                                                C002BackspaceScenario::kExpectedAfter[1]));
}

TEST(C002BackspaceObservationTest, RejectsUnchangedShortenedAndUnexpectedTransitions) {
  EXPECT_FALSE(IsExpectedC002BackspaceTransition(C002BackspaceScenario::kBefore,
                                                 C002BackspaceScenario::kBefore));
  EXPECT_FALSE(IsExpectedC002BackspaceTransition(C002BackspaceScenario::kBefore, L"にほ"));
  EXPECT_FALSE(IsExpectedC002BackspaceTransition(C002BackspaceScenario::kBefore, L"にほんk"));
}

TEST(CompatReportWriterTest, WritesStableSchemaAndRedactsUntrustedReasonText) {
  TemporaryDirectory temp;
  TargetConfig target;
  target.id = "notepad";
  target.display_name = "Notepad";
  target.app_id = "Microsoft.WindowsNotepad_8wekyb3d8bbwe!App";
  target.automation_level = "full";
  std::vector<CaseResult> results{
      {"C-001", ResultStatus::Pass, "expected-commit-observed", 12, {}},
      {"C-004", ResultStatus::Fail, "nihongo 日本語 private candidate", 34,
       temp.path() / "failures" / "C-004_fail"},
      {"C-003", ResultStatus::FailingSkip, "caret-rectangle-unavailable", 56, {}},
  };

  CasePlan plan;
  plan.executed = {"C-001", "C-004", "C-003"};
  ASSERT_TRUE(WriteReports(temp.path(), target, results, plan));
  const std::string json_text = ReadFile(temp.path() / "report.json");
  const std::string markdown = ReadFile(temp.path() / "report.md");
  const auto parsed = azookey::ipc::json::Parse(json_text);
  ASSERT_TRUE(parsed);
  ASSERT_TRUE(parsed->IsObject());
  EXPECT_EQ(parsed->GetInt("schema_version"), 1);
  const auto* summary = parsed->FindObject("summary");
  ASSERT_NE(summary, nullptr);
  EXPECT_EQ(azookey::ipc::json::Value(*summary).GetUInt("pass"), 1u);
  EXPECT_EQ(azookey::ipc::json::Value(*summary).GetUInt("fail"), 1u);
  EXPECT_EQ(azookey::ipc::json::Value(*summary).GetUInt("failing_skip"), 1u);
  EXPECT_EQ(json_text.find("nihongo"), std::string::npos);
  EXPECT_EQ(json_text.find("日本語"), std::string::npos);
  EXPECT_EQ(json_text.find("\"actual_available\""), std::string::npos);
  EXPECT_EQ(json_text.find("\"tip_events\""), std::string::npos);
  EXPECT_EQ(markdown.find("nihongo"), std::string::npos);
  EXPECT_EQ(markdown.find("日本語"), std::string::npos);
  EXPECT_NE(json_text.find("redacted-detail"), std::string::npos);
  EXPECT_NE(markdown.find("<!-- azookey-compat-report:notepad -->"), std::string::npos);
  EXPECT_NE(markdown.find("**Outcome: FAIL**"), std::string::npos);
  EXPECT_NE(markdown.find("<summary>Case details</summary>"), std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(temp.path() / "logs"));
  EXPECT_EQ(markdown.find("Excluded cases"), std::string::npos);
}

std::vector<std::string> JsonStrings(const azookey::ipc::json::Object& object,
                                     std::string_view key) {
  std::vector<std::string> values;
  const azookey::ipc::json::Value value(object);
  const auto* array = value.GetArray(key);
  if (!array) return values;
  for (const auto& item : *array) values.push_back(item.AsString());
  return values;
}

TEST(CompatReportWriterTest, RecordsExecutedExcludedAndPrerequisiteCases) {
  TemporaryDirectory temp;
  TargetConfig target;
  target.id = "notepad";
  CasePlan plan;
  plan.executed = {"C-001", "C-010"};
  plan.excluded = {"C-002", "C-011"};
  plan.prerequisites_added = {"C-001"};
  std::vector<CaseResult> results{
      {"C-001", ResultStatus::Pass, "expected-commit-observed", 12, {}},
      {"C-010", ResultStatus::Pass, "host-recovered", 34, {}},
  };

  ASSERT_TRUE(WriteReports(temp.path(), target, results, plan));
  const auto parsed = azookey::ipc::json::Parse(ReadFile(temp.path() / "report.json"));
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->GetInt("schema_version"), 1);
  const auto* selection = parsed->FindObject("case_selection");
  ASSERT_NE(selection, nullptr);
  EXPECT_EQ(JsonStrings(*selection, "executed"), (std::vector<std::string>{"C-001", "C-010"}));
  EXPECT_EQ(JsonStrings(*selection, "excluded"), (std::vector<std::string>{"C-002", "C-011"}));
  EXPECT_EQ(JsonStrings(*selection, "prerequisites_added"), std::vector<std::string>{"C-001"});
  EXPECT_EQ(azookey::ipc::json::Value(*selection).GetBool("baseline_case_excluded"), false);
  const std::string markdown = ReadFile(temp.path() / "report.md");
  EXPECT_NE(markdown.find("Excluded cases (not run): C-002, C-011"), std::string::npos);
  EXPECT_NE(markdown.find("Prerequisite cases added: C-001"), std::string::npos);
}

TEST(CaseSelectionTest, ParsesCommaSeparatedUniqueCaseIds) {
  EXPECT_EQ(ParseCaseIdList(L"C-001,C-004"), (std::vector<std::string>{"C-001", "C-004"}));
  EXPECT_EQ(ParseCaseIdList(L"C-010"), std::vector<std::string>{"C-010"});
  for (const auto* text : {L"", L"C-001,", L",C-001", L"C-001,,C-004", L"C-001, C-004", L"c-001",
                           L"C-1", L"C-0001", L"C-00a", L"C-001,C-001"}) {
    EXPECT_FALSE(ParseCaseIdList(text)) << std::filesystem::path(text).string();
  }
}

TEST(CompatScenarioTest, ParsesKeysModifiersAndEmptyExpectation) {
  const std::wstring_view arguments[] = {
      L"--expect",   L"",
      L"--scenario", L" n i h o n g o\tSpace Enter Ctrl+Shift+Left 1 F6 VK_BA ",
      L"--target",   L"target.json",
      L"--output",   L"report"};
  std::string error;
  const auto parsed = ParseRunnerOptions(arguments, error);
  ASSERT_TRUE(parsed);
  ASSERT_TRUE(parsed->scenario);
  const auto& scenario = *parsed->scenario;
  std::vector<WORD> key_codes;
  for (const auto& key : scenario.keys) key_codes.push_back(key.virtual_key);
  ASSERT_EQ(key_codes, (std::vector<WORD>{'N', 'I', 'H', 'O', 'N', 'G', 'O', VK_SPACE, VK_RETURN,
                                          VK_LEFT, '1', VK_F6, VK_OEM_1}));
  EXPECT_EQ(scenario.keys[9].modifiers, (std::vector<WORD>{VK_CONTROL, VK_SHIFT}));
  EXPECT_TRUE(scenario.expected.empty());
  EXPECT_EQ(parsed->target_path, std::filesystem::path(L"target.json"));
  EXPECT_EQ(parsed->output_path, std::filesystem::path(L"report"));
}

TEST(CompatScenarioTest, RejectsInvalidKeysMissingValuesAndConflictingOptions) {
  const std::vector<std::vector<std::wstring_view>> invalid = {
      {L"--scenario"},
      {L"--expect", L"日本語"},
      {L"--scenario", L"Enter"},
      {L"--scenario", L"Enter", L"--expect"},
      {L"--scenario", L"Enter", L"--expect", L"", L"--expect", L""},
      {L"--scenario", L"Enter", L"--expect", L"", L"--scenario", L"Space"},
      {L"--scenario", L"Enter", L"--expect", L"", L"--cases", L"C-001"},
      {L"--scenario", L"Enter", L"--expect", L"", L"--skip", L"C-001"},
      {L"--scenario", L"Enter", L"--expect", L"", L"--settle-reads"},
  };
  std::string error;
  for (const auto& arguments : invalid) EXPECT_FALSE(ParseRunnerOptions(arguments, error));
  for (const auto* key :
       {L"", L" \t", L"unknown", L"Ctrl+", L"Ctrl+ctrl+Enter", L"+Enter", L"Alt++Enter",
        L"Win+Enter", L"Enter,Space", L"VK_01", L"VK_FF", L"VK_I1"}) {
    const std::wstring_view arguments[] = {L"--scenario", key, L"--expect", L""};
    EXPECT_FALSE(ParseRunnerOptions(arguments, error));
  }
}

TEST(CompatScenarioTest, MatchesWholeTextAndCountsCodePoints) {
  ScenarioReport report;
  EXPECT_TRUE(EvaluateScenario(L"日本😀", L"日本😀", report));
  EXPECT_EQ(report.actual_code_points, 3u);
  EXPECT_EQ(report.expected_code_points, 3u);
  EXPECT_FALSE(EvaluateScenario(L"日本😀", L"日本😃", report));
  EXPECT_EQ(report.actual_code_points, report.expected_code_points);
  EXPECT_FALSE(EvaluateScenario(L"日本語\n", L"日本語", report));
  EXPECT_EQ(report.actual_code_points, 4u);
  EXPECT_TRUE(EvaluateScenario(L"", L"", report));
  EXPECT_EQ(report.actual_code_points, 0u);
  EXPECT_FALSE(EvaluateScenario(std::nullopt, L"", report));
  EXPECT_FALSE(report.actual_code_points);
}

TEST(CompatScenarioTest, ReportsOnlyRedactedValuesAndTargetTipEvents) {
  const auto events = ScenarioTipEvents(
      R"json({"component":"tip","event":"candidate_ui_begin","process_id":1}
{"component":"tip","event":"conversion_selected","surface":"sample-actual","process_id":1}
{"component":"tip","event":"conversion_selected","process_id":1}
{"component":"host","event":"key_path_commit","process_id":1}
{"component":"tip","event":"key_path_commit","process_id":2}
{"component":"tip","event":"sample-log-body","process_id":1}
{"component":"tip","event":"key_path_terminated_commit","process_id":1})json",
      1);
  EXPECT_EQ(events, (std::vector<std::string>{"candidate_ui_begin", "conversion_selected"}));

  TemporaryDirectory temp;
  TargetConfig target;
  target.id = "notepad";
  CasePlan plan;
  plan.executed = {kScenarioId};
  plan.excluded = {"C-001"};
  ScenarioReport scenario;
  EXPECT_FALSE(EvaluateScenario(L"sample-actual", L"sample-expected", scenario));
  scenario.tip_events = events;
  const std::vector<CaseResult> results{
      {kScenarioId, ResultStatus::Fail, "expected-commit-not-observed", 1, {}},
  };
  ASSERT_TRUE(WriteReports(temp.path(), target, results, plan, &scenario));
  const auto json = ReadFile(temp.path() / "report.json");
  const auto markdown = ReadFile(temp.path() / "report.md");
  for (const auto* body : {"sample-actual", "sample-expected", "sample-log-body"}) {
    EXPECT_EQ(json.find(body), std::string::npos);
    EXPECT_EQ(markdown.find(body), std::string::npos);
  }
  const auto parsed = azookey::ipc::json::Parse(json);
  ASSERT_TRUE(parsed);
  const auto* items = parsed->GetArray("results");
  ASSERT_NE(items, nullptr);
  ASSERT_EQ(items->size(), 1u);
  const auto& item = items->front();
  EXPECT_EQ(item.GetString("id"), kScenarioId);
  EXPECT_EQ(item.GetString("status"), "fail");
  EXPECT_EQ(item.GetString("actual"), "***redacted***");
  EXPECT_EQ(item.GetString("expected"), "***redacted***");
  EXPECT_EQ(item.GetBool("actual_available"), true);
  EXPECT_EQ(item.GetUInt("actual_code_points"), 13u);
  EXPECT_EQ(item.GetUInt("expected_code_points"), 15u);
  EXPECT_EQ(JsonStrings(item.AsObject(), "tip_events"), events);

  EXPECT_FALSE(EvaluateScenario(std::nullopt, L"sample-expected", scenario));
  const std::vector<CaseResult> unavailable_results{
      {kScenarioId, ResultStatus::FailingSkip, "text-pattern-unavailable", 1, {}},
  };
  ASSERT_TRUE(WriteReports(temp.path(), target, unavailable_results, plan, &scenario));
  const auto unavailable = azookey::ipc::json::Parse(ReadFile(temp.path() / "report.json"));
  ASSERT_TRUE(unavailable);
  const auto* unavailable_items = unavailable->GetArray("results");
  ASSERT_NE(unavailable_items, nullptr);
  ASSERT_EQ(unavailable_items->size(), 1u);
  EXPECT_EQ(unavailable_items->front().GetBool("actual_available"), false);
  const auto* actual_count = unavailable_items->front().Find("actual_code_points");
  ASSERT_NE(actual_count, nullptr);
  EXPECT_TRUE(actual_count->IsNull());
}

class CaseSelectionPlanTest : public ::testing::Test {
 protected:
  const std::vector<std::string> target_cases{"C-001", "C-002", "C-011", "C-012", "C-013", "C-010"};
  const std::set<std::string> dependents{"C-002", "C-010", "C-012", "C-013"};

  std::optional<CasePlan> Plan(std::optional<std::vector<std::string>> requested,
                               std::vector<std::string> skipped, std::string* error = nullptr) {
    return PlanCaseSelection(target_cases, requested, skipped, dependents, error);
  }
};

TEST_F(CaseSelectionPlanTest, SelectsEveryTargetCaseInTargetOrderByDefault) {
  const auto plan = Plan(std::nullopt, {});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, target_cases);
  EXPECT_TRUE(plan->excluded.empty());
  EXPECT_TRUE(plan->prerequisites_added.empty());
  EXPECT_FALSE(plan->baseline_case_excluded);
}

TEST_F(CaseSelectionPlanTest, SkipKeepsBaselineAndLeavesHostFaultsForALaterRun) {
  const auto plan = Plan(std::nullopt, {"C-013", "C-010"});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, (std::vector<std::string>{"C-001", "C-002", "C-011", "C-012"}));
  EXPECT_EQ(plan->excluded, (std::vector<std::string>{"C-013", "C-010"}));
  EXPECT_FALSE(plan->baseline_case_excluded);
}

TEST_F(CaseSelectionPlanTest, CasesKeepTargetOrderAndRecordEveryUnselectedCase) {
  const auto plan = Plan(std::vector<std::string>{"C-010", "C-001"}, {});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, (std::vector<std::string>{"C-001", "C-010"}));
  EXPECT_EQ(plan->excluded, (std::vector<std::string>{"C-002", "C-011", "C-012", "C-013"}));
  EXPECT_TRUE(plan->prerequisites_added.empty());
}

TEST_F(CaseSelectionPlanTest, DependentCaseAloneAddsBaselinePrerequisite) {
  const auto plan = Plan(std::vector<std::string>{"C-010"}, {});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, (std::vector<std::string>{"C-001", "C-010"}));
  EXPECT_EQ(plan->prerequisites_added, std::vector<std::string>{"C-001"});
  EXPECT_FALSE(plan->baseline_case_excluded);
}

TEST_F(CaseSelectionPlanTest, HostHangAloneAddsBaselinePrerequisite) {
  const auto plan = Plan(std::vector<std::string>{"C-013"}, {});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, (std::vector<std::string>{"C-001", "C-013"}));
  EXPECT_EQ(plan->prerequisites_added, std::vector<std::string>{"C-001"});
}

TEST_F(CaseSelectionPlanTest, IndependentCaseAloneDoesNotAddBaseline) {
  const auto plan = Plan(std::vector<std::string>{"C-011"}, {});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, std::vector<std::string>{"C-011"});
  EXPECT_TRUE(plan->prerequisites_added.empty());
  EXPECT_FALSE(plan->baseline_case_excluded);
}

TEST_F(CaseSelectionPlanTest, SkippingBaselineMarksDependentsInsteadOfAddingIt) {
  const auto plan = Plan(std::vector<std::string>{"C-002", "C-011"}, {"C-001"});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, (std::vector<std::string>{"C-002", "C-011"}));
  EXPECT_TRUE(plan->prerequisites_added.empty());
  EXPECT_TRUE(plan->baseline_case_excluded);
}

TEST_F(CaseSelectionPlanTest, CombinesCasesAndSkipAndIgnoresSkipOutsideSelection) {
  const auto plan = Plan(std::vector<std::string>{"C-001", "C-002", "C-010"}, {"C-010", "C-012"});
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->executed, (std::vector<std::string>{"C-001", "C-002"}));
}

TEST_F(CaseSelectionPlanTest, RejectsUnknownCasesAndEmptySelection) {
  std::string error;
  EXPECT_FALSE(Plan(std::vector<std::string>{"C-014"}, {}, &error));
  EXPECT_NE(error.find("C-014"), std::string::npos);
  EXPECT_FALSE(Plan(std::nullopt, {"C-099"}, &error));
  EXPECT_NE(error.find("C-099"), std::string::npos);
  EXPECT_FALSE(Plan(std::vector<std::string>{"C-010"}, {"C-010"}, &error));
  EXPECT_FALSE(Plan(std::nullopt, target_cases, &error));
}

TEST(TargetConfigFilesTest, FullTargetsDeclareAutomationContract) {
  struct ExpectedTarget {
    const char* id;
    const char* app_id;
    const char* window_class;
    const char* editor_control_type;
    const char* editor_name;
  };
  constexpr std::array targets{
      ExpectedTarget{"notepad", "Microsoft.WindowsNotepad_8wekyb3d8bbwe!App", "Notepad", "document",
                     nullptr},
      ExpectedTarget{"vscode", "Microsoft.VisualStudioCode", "Chrome_WidgetWin_1", "document",
                     nullptr},
      ExpectedTarget{"edge", "MSEdge", "Chrome_WidgetWin_1", "edit",
                     "azooKey compatibility editor"},
      ExpectedTarget{"chrome", "Chrome", "Chrome_WidgetWin_1", "edit",
                     "azooKey compatibility editor"},
  };
  const std::set<std::string> expected_cases{
      "C-001", "C-002", "C-003", "C-004", "C-005", "C-006", "C-007", "C-008", "C-009", "C-010",
      "C-011", "C-012", "C-013", "C-014", "C-015", "C-016", "C-017", "C-018", "C-019",
  };

  for (const auto& expected : targets) {
    SCOPED_TRACE(expected.id);
    const auto path =
        std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) / (std::string(expected.id) + ".json");
    const auto parsed = azookey::ipc::json::Parse(ReadFile(path));
    ASSERT_TRUE(parsed);
    ASSERT_TRUE(parsed->IsObject());
    EXPECT_EQ(parsed->GetString("id"), expected.id);
    EXPECT_EQ(parsed->GetString("app_id"), expected.app_id);
    EXPECT_EQ(parsed->GetString("automation_level"), "full");

    const auto* window = parsed->FindObject("window");
    ASSERT_NE(window, nullptr);
    const azookey::ipc::json::Value window_value(*window);
    EXPECT_EQ(window_value.GetString("class"), expected.window_class);
    EXPECT_EQ(window_value.GetString("editor_control_type"), expected.editor_control_type);
    if (expected.editor_name) {
      EXPECT_EQ(window_value.GetString("editor_name"), expected.editor_name);
    } else {
      EXPECT_FALSE(window_value.GetString("editor_name").has_value());
    }

    const auto* cases = parsed->GetArray("cases");
    ASSERT_NE(cases, nullptr);
    std::set<std::string> actual_cases;
    for (const auto& item : *cases) {
      ASSERT_TRUE(item.IsString());
      actual_cases.insert(item.AsString());
    }
    EXPECT_EQ(actual_cases, expected_cases);
    EXPECT_EQ(cases->size(), expected_cases.size());
    ASSERT_FALSE(cases->empty());
    ASSERT_GE(cases->size(), 2u);
    EXPECT_EQ((*cases)[cases->size() - 2].AsString(), "C-013");
    EXPECT_EQ(cases->back().AsString(), "C-010");
  }
}

TEST(TargetConfigFilesTest, BrowsersAndVsCodeDeclareDocumentedWorkarounds) {
  const auto load = [](std::string_view id) {
    return azookey::ipc::json::Parse(
        ReadFile(std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) / (std::string(id) + ".json")));
  };

  struct ExpectedBrowser {
    const char* id;
    const char* executable;
    const char* private_window_argument;
  };
  for (const auto& browser : {ExpectedBrowser{"edge", "msedge.exe", "--inprivate"},
                              ExpectedBrowser{"chrome", "chrome.exe", "--incognito"}}) {
    SCOPED_TRACE(browser.id);
    const auto parsed = load(browser.id);
    ASSERT_TRUE(parsed);
    const auto* workarounds = parsed->FindObject("workarounds");
    ASSERT_NE(workarounds, nullptr);
    const azookey::ipc::json::Value workaround_value(*workarounds);
    EXPECT_EQ(workaround_value.GetBool("prefer_get_text_ext"), true);
    EXPECT_EQ(workaround_value.GetString("display_attribute_fallback"), "ime-default-rendering");
    EXPECT_EQ(workaround_value.GetString("read_source"), "value");
    EXPECT_EQ(workaround_value.GetBool("clear_with_keyboard"), true);
    const auto config = LoadTargetConfig(std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) /
                                         (std::string(browser.id) + ".json"));
    ASSERT_TRUE(config);
    EXPECT_EQ(config->read_source_policy, ReadSourcePolicy::ValueOnly);
    EXPECT_TRUE(config->clear_with_keyboard);
    const auto* launch = parsed->FindObject("launch");
    ASSERT_NE(launch, nullptr);
    const azookey::ipc::json::Value launch_value(*launch);
    EXPECT_EQ(launch_value.GetString("executable"), browser.executable);
    const auto* args = launch_value.GetArray("args");
    ASSERT_NE(args, nullptr);
    EXPECT_TRUE(std::any_of(args->begin(), args->end(), [&](const auto& arg) {
      return arg.IsString() && arg.AsString() == browser.private_window_argument;
    }));
    const auto* document = launch_value.FindObject("temporary_document");
    ASSERT_NE(document, nullptr);
    EXPECT_EQ(azookey::ipc::json::Value(*document).GetBool("save_before_close"), false);
  }
  for (const char* other : {"notepad", "vscode"}) {
    const auto other_config = LoadTargetConfig(std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) /
                                               (std::string(other) + ".json"));
    ASSERT_TRUE(other_config) << other;
    EXPECT_EQ(other_config->read_source_policy, ReadSourcePolicy::Auto) << other;
    EXPECT_FALSE(other_config->clear_with_keyboard) << other;
  }

  const auto vscode = load("vscode");
  ASSERT_TRUE(vscode);
  const auto* vscode_workarounds = vscode->FindObject("workarounds");
  ASSERT_NE(vscode_workarounds, nullptr);
  const azookey::ipc::json::Value vscode_value(*vscode_workarounds);
  EXPECT_EQ(vscode_value.GetBool("prefer_ime_candidates_during_preedit"), true);
  EXPECT_EQ(vscode_value.GetBool("ignore_electron_ime_event_order"), true);
}

TEST(TargetConfigFilesTest, NotepadAllowsOnlyOwnedTemporaryDocumentInReusedWindow) {
  const auto path = std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) / "notepad.json";
  const auto parsed = azookey::ipc::json::Parse(ReadFile(path));
  ASSERT_TRUE(parsed);
  const auto* workarounds = parsed->FindObject("workarounds");
  ASSERT_NE(workarounds, nullptr);
  const azookey::ipc::json::Value workaround_value(*workarounds);
  EXPECT_EQ(workaround_value.GetBool("require_new_window"), false);
  EXPECT_EQ(workaround_value.GetBool("use_temporary_document"), true);
  EXPECT_EQ(workaround_value.GetBool("allow_reused_window_for_temporary_document"), true);

  const auto config = LoadTargetConfig(path);
  ASSERT_TRUE(config);
  EXPECT_FALSE(config->require_new_window);
  EXPECT_TRUE(config->use_temporary_document);
  EXPECT_TRUE(config->allow_reused_window_for_temporary_document);
}

TEST(TargetConfigFilesTest, VerifiedTargetsKeepTheDefaultOwnershipAndClearing) {
  for (const char* id : {"notepad", "vscode", "edge", "chrome"}) {
    SCOPED_TRACE(id);
    const auto config = LoadTargetConfig(std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) /
                                         (std::string(id) + ".json"));
    ASSERT_TRUE(config);
    EXPECT_TRUE(config->process_executable.empty());
    EXPECT_TRUE(config->title_contains.empty());
    EXPECT_EQ(config->clear_method, ClearMethod::Default);
    EXPECT_TRUE(IsTargetImage(std::filesystem::path(L"C:\\apps") / config->executable, *config));
    EXPECT_TRUE(IsTargetTitle(L"", *config));
    EXPECT_EQ(SelectClearStrategy(*config), config->clear_with_keyboard
                                                ? ClearStrategy::Keyboard
                                                : ClearStrategy::ValueThenKeyboard);
  }
}

TEST(TargetConfigFilesTest, OnlyEdgeRefocusesWithTab) {
  for (const auto* id : {"notepad", "vscode", "chrome", "edge", "unverified/windows-terminal"}) {
    SCOPED_TRACE(id);
    const auto config = LoadTargetConfig(std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) /
                                         (std::string(id) + ".json"));
    ASSERT_TRUE(config.has_value());
    EXPECT_EQ(config->refocus_with_tab, std::string_view(id) == "edge");
  }
}

TEST(TargetConfigFilesTest, UnverifiedWindowsTerminalOwnsOnlyItsTitledWindow) {
  const auto config = LoadTargetConfig(std::filesystem::path(AZOOKEY_COMPAT_TARGETS_DIR) /
                                       "unverified" / "windows-terminal.json");
  ASSERT_TRUE(config);
  EXPECT_EQ(config->id, "windows-terminal");
  EXPECT_EQ(config->cases, (std::vector<std::string>{"C-001", "C-004"}));
  EXPECT_FALSE(config->use_temporary_document);
  EXPECT_EQ(SelectClearStrategy(*config), ClearStrategy::EscapeOnly);
  EXPECT_TRUE(IsTargetImage(L"C:\\apps\\windowsterminal.exe", *config));
  EXPECT_FALSE(IsTargetImage(L"C:\\apps\\wt.exe", *config));

  // The title token is the same one the launch arguments carry.
  ASSERT_FALSE(config->title_contains.empty());
  EXPECT_EQ(config->title_contains.find(L'{'), std::wstring::npos);
  const auto title_option =
      std::find(config->arguments.begin(), config->arguments.end(), L"--title");
  ASSERT_NE(title_option, config->arguments.end());
  ASSERT_NE(std::next(title_option), config->arguments.end());
  EXPECT_EQ(*std::next(title_option), config->title_contains);
  EXPECT_TRUE(IsTargetTitle(config->title_contains, *config));
  EXPECT_FALSE(IsTargetTitle(L"Windows PowerShell", *config));

  // The keys are typed into a loop that stores each line and runs nothing.
  const std::vector<std::wstring> loop{L"cmd.exe", L"/d",   L"/q", L"/v:off", L"/c",
                                       L"for",     L"/l",   L"%i", L"in",     L"(1,0,2)",
                                       L"do",      L"@set", L"/p", L"_="};
  ASSERT_GE(config->arguments.size(), loop.size());
  EXPECT_TRUE(std::equal(loop.begin(), loop.end(), config->arguments.end() - loop.size()));
}

TEST(TargetConfigLoaderTest, ReplacesEveryRunToken) {
  TargetConfig config;
  config.arguments = {L"{run_token}", L"a-{run_token}-{run_token}", L"plain"};
  config.title_contains = L"{run_token}";

  ApplyRunToken(config, L"token");

  EXPECT_EQ(config.arguments, (std::vector<std::wstring>{L"token", L"a-token-token", L"plain"}));
  EXPECT_EQ(config.title_contains, L"token");
}

TEST(TargetConfigLoaderTest, RejectsUnusableOwnershipAndClearingSettings) {
  TemporaryDirectory temp;
  const auto load = [&](std::string_view window_extra, std::string_view workarounds) {
    const auto path = temp.path() / "target.json";
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        << R"({"id":"t","display_name":"T","app_id":"T","automation_level":"full",)"
        << R"("launch":{"executable":"t.exe"},"window":{"class":"c","edit_control_class":"e",)"
        << R"("candidate_window_class":"w")" << window_extra << R"(},"cases":["C-001"],)"
        << R"("workarounds":{)" << workarounds << "}}";
    return LoadTargetConfig(path);
  };

  const auto plain = load("", "");
  ASSERT_TRUE(plain);
  EXPECT_TRUE(plain->process_executable.empty());
  EXPECT_TRUE(plain->title_contains.empty());
  EXPECT_EQ(plain->clear_method, ClearMethod::Default);

  EXPECT_TRUE(
      load(R"(,"process_executable":"p.exe","title_contains":"x")", R"("clear_method":"escape")"));
  for (const auto* window_extra : {R"(,"process_executable":"")", R"(,"process_executable":1)",
                                   R"(,"title_contains":"")", R"(,"title_contains":false)"}) {
    EXPECT_FALSE(load(window_extra, "")) << window_extra;
  }
  for (const auto* workarounds : {R"("clear_method":"keyboard")", R"("clear_method":true)",
                                  R"("clear_method":"escape","clear_with_keyboard":true)",
                                  R"("refocus_with_tab":"true")", R"("refocus_with_tab":1)"}) {
    EXPECT_FALSE(load("", workarounds)) << workarounds;
  }
}

// Plays the editor focus for RefocusEditor. Each action records itself and may change
// where the focus is.
struct FakeEditorFocus {
  bool focused{false};
  bool set_focus_works{true};
  bool tab_sent{true};
  bool tab_leaves{true};
  bool shift_tab_sent{true};
  bool shift_tab_returns{true};
  bool query_fails_after_tab{false};
  // Polls before a change made by an action becomes visible.
  int delay{0};
  std::vector<std::string> steps;

  EditorFocusActions Actions() {
    return {
        [this]() -> std::optional<bool> {
          if (query_fails_after_tab && !steps.empty() && steps.back() == "tab") return std::nullopt;
          if (pending_ && remaining_-- <= 0) {
            focused = next_;
            pending_ = false;
          }
          return focused;
        },
        [this] {
          steps.emplace_back("set_focus");
          if (set_focus_works) Change(true);
        },
        [this] {
          steps.emplace_back("tab");
          if (tab_sent && tab_leaves) Change(false);
          return tab_sent;
        },
        [this] {
          steps.emplace_back("shift_tab");
          if (shift_tab_sent && shift_tab_returns) Change(true);
          return shift_tab_sent;
        },
        [] {},
    };
  }

 private:
  void Change(bool value) {
    pending_ = true;
    next_ = value;
    remaining_ = delay;
  }
  bool pending_{false};
  bool next_{false};
  int remaining_{0};
};

const std::vector<std::string> kRoundTrip{"set_focus", "tab", "shift_tab"};

TEST(EditorFocusTest, LeavesTheEditorAndComesBackAfterSetFocus) {
  for (const int delay : {0, kEditorFocusPolls - 1}) {
    SCOPED_TRACE(delay);
    FakeEditorFocus fake;
    fake.delay = delay;
    EXPECT_EQ(RefocusEditor(fake.Actions(), false), RefocusOutcome::Refocused);
    EXPECT_EQ(fake.steps, kRoundTrip);
    EXPECT_TRUE(fake.focused);
  }
  // An editor that already had the focus still makes the round trip the first time.
  FakeEditorFocus focused;
  focused.focused = true;
  EXPECT_EQ(RefocusEditor(focused.Actions(), false), RefocusOutcome::Refocused);
  EXPECT_EQ(focused.steps, kRoundTrip);
}

TEST(EditorFocusTest, SendsNothingToAnEditorThatKeptTheFocus) {
  FakeEditorFocus kept;
  kept.focused = true;
  EXPECT_EQ(RefocusEditor(kept.Actions(), true), RefocusOutcome::Kept);
  EXPECT_TRUE(kept.steps.empty());

  FakeEditorFocus moved;
  EXPECT_EQ(RefocusEditor(moved.Actions(), true), RefocusOutcome::Refocused);
  EXPECT_EQ(moved.steps, kRoundTrip);
}

TEST(EditorFocusTest, StopsBeforeTheNextKeyWhenTheFocusIsNotWhereItShouldBe) {
  const auto run = [](auto configure) {
    FakeEditorFocus fake;
    configure(fake);
    const RefocusOutcome outcome = RefocusEditor(fake.Actions(), false);
    EXPECT_FALSE(IsRefocused(outcome));
    return std::pair{outcome, fake.steps};
  };
  using Steps = std::vector<std::string>;
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.set_focus_works = false; }),
            (std::pair{RefocusOutcome::EditorNotFocused, Steps{"set_focus"}}));
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.tab_sent = false; }),
            (std::pair{RefocusOutcome::TabNotSent, Steps{"set_focus", "tab"}}));
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.query_fails_after_tab = true; }).first,
            RefocusOutcome::TabStayed);
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.tab_leaves = false; }),
            (std::pair{RefocusOutcome::TabStayed, Steps{"set_focus", "tab"}}));
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.shift_tab_sent = false; }),
            (std::pair{RefocusOutcome::ShiftTabNotSent, kRoundTrip}));
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.shift_tab_returns = false; }),
            (std::pair{RefocusOutcome::NotReturned, kRoundTrip}));
  EXPECT_EQ(run([](FakeEditorFocus& f) { f.delay = kEditorFocusPolls; }).first,
            RefocusOutcome::EditorNotFocused);
}

TEST(TargetConfigLoaderTest, LoadsTemporaryDocumentEditorIdentityAndCloseGracePeriod) {
  TemporaryDirectory temp;
  const auto path = temp.path() / "target.json";
  WriteFile(path, kTargetConfigJson);

  const auto config = LoadTargetConfig(path);
  ASSERT_TRUE(config);
  EXPECT_EQ(config->id, "test-target");
  EXPECT_EQ(config->editor_control_type, "edit");
  EXPECT_EQ(config->editor_name, L"compat editor");
  EXPECT_TRUE(config->use_temporary_document);
  EXPECT_TRUE(config->save_temporary_document_before_close);
  EXPECT_FALSE(config->require_new_window);
  EXPECT_TRUE(config->allow_reused_window_for_temporary_document);
  EXPECT_EQ(config->close_grace_period_ms, 5000u);

  const auto document = CreateTemporaryDocument(*config);
  ASSERT_FALSE(document.empty());
  EXPECT_EQ(document.extension(), L".html");
  EXPECT_EQ(ReadFile(document), "<textarea aria-label=\"compat editor\"></textarea>");
  std::error_code ec;
  std::filesystem::remove(document, ec);
  EXPECT_FALSE(ec);
}

TEST(TargetConfigLoaderTest, RejectsInvalidIdentifierControlTypeAndExtension) {
  std::string invalid_id(kTargetConfigJson);
  invalid_id.replace(invalid_id.find("test-target"), 11, "test_target");
  EXPECT_FALSE(LoadTargetConfigText(invalid_id));

  std::string invalid_control_type(kTargetConfigJson);
  invalid_control_type.replace(invalid_control_type.find("\"edit\""), 6, "\"button\"");
  EXPECT_FALSE(LoadTargetConfigText(invalid_control_type));

  std::string invalid_extension(kTargetConfigJson);
  invalid_extension.replace(invalid_extension.find(".html"), 5, "html");
  EXPECT_FALSE(LoadTargetConfigText(invalid_extension));
}

TEST(TargetConfigLoaderTest, ReusedWindowRequiresTemporaryDocument) {
  std::string reused_window_without_temporary_document(kTargetConfigJson);
  constexpr std::string_view kTemporaryDocumentKey = "\"temporary_document\"";
  const auto key_position = reused_window_without_temporary_document.find(kTemporaryDocumentKey);
  ASSERT_NE(key_position, std::string::npos);
  reused_window_without_temporary_document.replace(key_position, kTemporaryDocumentKey.size(),
                                                   "\"ignored_document\"");
  EXPECT_FALSE(LoadTargetConfigText(reused_window_without_temporary_document));
}

TEST(TargetConfigLoaderTest, ReusedWindowRequiresSaveBeforeClose) {
  std::string reused_window_without_safe_save(kTargetConfigJson);
  const auto contents_key = reused_window_without_safe_save.find("\"contents\"");
  ASSERT_NE(contents_key, std::string::npos);
  reused_window_without_safe_save.insert(contents_key, "\"save_before_close\": false, ");
  EXPECT_FALSE(LoadTargetConfigText(reused_window_without_safe_save));
}

TEST(TargetConfigLoaderTest, ReusedWindowConflictsWithNewWindowRequirement) {
  std::string conflicting_requirements(kTargetConfigJson);
  constexpr std::string_view kDisabledRequirement = "\"require_new_window\": false";
  const auto require_new_window = conflicting_requirements.find(kDisabledRequirement);
  ASSERT_NE(require_new_window, std::string::npos);
  conflicting_requirements.replace(require_new_window, kDisabledRequirement.size(),
                                   "\"require_new_window\": true");
  EXPECT_FALSE(LoadTargetConfigText(conflicting_requirements));
}

TEST(TargetConfigLoaderTest, ResolvesSearchPathAppPathsAndQuotedConfiguredPaths) {
  const auto notepad = ResolveExecutable(L"notepad.exe");
  EXPECT_EQ(notepad.source, ExecutableResolutionSource::SearchPath);
  EXPECT_TRUE(std::filesystem::exists(notepad.path));

  const auto edge = ResolveExecutable(L"msedge.exe");
  EXPECT_NE(edge.source, ExecutableResolutionSource::Unresolved);
  EXPECT_TRUE(std::filesystem::exists(edge.path));

  TemporaryDirectory temp;
  const auto configured_path = temp.path() / "quoted app.exe";
  WriteFile(configured_path, "");
  const auto quoted = std::filesystem::path(L"\"" + configured_path.wstring() + L"\"");
  const auto configured = ResolveExecutable(quoted);
  EXPECT_EQ(configured.source, ExecutableResolutionSource::ConfiguredPath);
  EXPECT_EQ(configured.path, configured_path);
}

TEST(CompatReportWriterTest, RejectsInvalidTargetId) {
  TemporaryDirectory temp;
  TargetConfig target;
  target.id = "vs_code";
  EXPECT_FALSE(WriteReports(temp.path(), target, {}, {}));
}

TEST(CompatReportWriterTest, RejectsNonEmptyOutputDirectory) {
  TemporaryDirectory temp;
  std::ofstream(temp.path() / "existing.txt") << "existing";
  EXPECT_FALSE(PrepareOutputDirectory(temp.path()));
}

TEST(ScreenshotCaptureTest, GeometryOverlayContainsNoSourcePixels) {
  constexpr int kWidth = 4;
  constexpr int kHeight = 3;
  constexpr int kStride = kWidth * 4;
  std::array<uint8_t, kStride * kHeight> pixels;
  pixels.fill(0x7f);
  RenderGeometryOverlay(pixels.data(), kWidth, kHeight, kStride, POINT{10, 20},
                        {RECT{11, 21, 13, 23}});

  for (size_t offset = 0; offset < pixels.size(); offset += 4) {
    EXPECT_NE(pixels[offset + 0], 0x7f);
    EXPECT_NE(pixels[offset + 1], 0x7f);
    EXPECT_NE(pixels[offset + 2], 0x7f);
    EXPECT_EQ(pixels[offset + 3], 0xff);
  }
}

TEST(CaseSupportTest, CandidateGeometryUsesPhysicalDpiScalingAndMonitorBounds) {
  const RECT caret{100, 100, 102, 120};
  const RECT candidate_at_150{190, 120, 310, 220};
  const RECT monitor{0, 0, 400, 300};
  EXPECT_TRUE(IsCandidateNearCaretAtDpi(candidate_at_150, caret, 144));
  EXPECT_TRUE(IsRectWithinBounds(candidate_at_150, monitor));
  EXPECT_FALSE(IsCandidateNearCaretAtDpi(candidate_at_150, caret, 96));
  EXPECT_FALSE(IsRectWithinBounds(RECT{-1, 0, 10, 10}, monitor));
}

TEST(ClipboardIsolationTest, RestoresClipboardWhenActionFails) {
  FakeClipboardAccess clipboard;
  const auto status = RunWithClipboardIsolation(clipboard, L"deterministic",
                                                [] { return ClipboardActionStatus::Failed; });
  EXPECT_EQ(status, ClipboardIsolationStatus::ActionFailed);
  EXPECT_TRUE(clipboard.restored);
  EXPECT_EQ(clipboard.replacement, L"deterministic");
  EXPECT_EQ(clipboard.calls, (std::vector<std::string>{"backup", "replace", "restore"}));
}

TEST(ClipboardIsolationTest, RestoresClipboardWhenActionThrows) {
  FakeClipboardAccess clipboard;
  const auto status = RunWithClipboardIsolation(clipboard, L"deterministic", [] {
    throw std::runtime_error("fixed test exception");
    return ClipboardActionStatus::Completed;
  });
  EXPECT_EQ(status, ClipboardIsolationStatus::ActionFailed);
  EXPECT_TRUE(clipboard.restored);
  EXPECT_EQ(clipboard.calls, (std::vector<std::string>{"backup", "replace", "restore"}));
}

TEST(ClipboardIsolationTest, ReportsBackupUnavailableWithoutMutatingClipboard) {
  FakeClipboardAccess clipboard;
  clipboard.backup_succeeds = false;
  EXPECT_EQ(RunWithClipboardIsolation(clipboard, L"deterministic",
                                      [] { return ClipboardActionStatus::Completed; }),
            ClipboardIsolationStatus::BackupUnavailable);
  EXPECT_EQ(clipboard.calls, (std::vector<std::string>{"backup"}));
}

TEST(ClipboardIsolationTest, RestoresAfterReplacementFailure) {
  FakeClipboardAccess clipboard;
  clipboard.replacement_succeeds = false;
  EXPECT_EQ(RunWithClipboardIsolation(clipboard, L"deterministic",
                                      [] { return ClipboardActionStatus::Completed; }),
            ClipboardIsolationStatus::ReplacementFailed);
  EXPECT_TRUE(clipboard.restored);
  EXPECT_EQ(clipboard.calls, (std::vector<std::string>{"backup", "replace", "restore"}));
}

TEST(ClipboardIsolationTest, PreservesFailingSkipActionClassification) {
  FakeClipboardAccess clipboard;
  EXPECT_EQ(RunWithClipboardIsolation(clipboard, L"deterministic",
                                      [] { return ClipboardActionStatus::FailingSkip; }),
            ClipboardIsolationStatus::ActionSkipped);
  EXPECT_TRUE(clipboard.restored);
}

TEST(ClipboardIsolationTest, ReportsRestoreFailure) {
  FakeClipboardAccess clipboard;
  clipboard.restore_succeeds = false;
  EXPECT_EQ(RunWithClipboardIsolation(clipboard, L"deterministic",
                                      [] { return ClipboardActionStatus::Completed; }),
            ClipboardIsolationStatus::RestoreFailed);
  EXPECT_EQ(clipboard.calls, (std::vector<std::string>{"backup", "replace", "restore"}));
}

TEST(WindowOwnershipTest, SelectsNewWindowOwnedByLaunchedProcess) {
  const std::array observations{
      TargetWindowObservation{
          .window_id = 1, .process_id = 42, .existed_before = false, .executable_matches = true},
  };

  const auto selection = SelectTargetSurface(observations, 42, true);

  EXPECT_EQ(selection.window_id, 1u);
  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::Window);
  EXPECT_EQ(selection.failure, TargetSurfaceFailure::None);
  EXPECT_TRUE(selection.window_process_is_launched_process);
}

TEST(WindowOwnershipTest, SelectsNewWindowCreatedByExistingTargetProcess) {
  const std::array observations{
      TargetWindowObservation{
          .window_id = 1, .process_id = 7, .existed_before = true, .executable_matches = true},
      TargetWindowObservation{
          .window_id = 2, .process_id = 7, .existed_before = false, .executable_matches = true},
  };

  const auto selection = SelectTargetSurface(observations, 42, true);

  EXPECT_EQ(selection.window_id, 2u);
  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::Window);
  EXPECT_EQ(selection.failure, TargetSurfaceFailure::None);
  EXPECT_FALSE(selection.window_process_is_launched_process);
}

TEST(WindowOwnershipTest, SelectsTemporaryDocumentInReusedWindow) {
  const std::array observations{
      TargetWindowObservation{.window_id = 1,
                              .process_id = 7,
                              .existed_before = true,
                              .executable_matches = true,
                              .temporary_document_selected = true},
  };

  const auto selection = SelectTargetSurface(observations, 42, true);

  EXPECT_EQ(selection.window_id, 1u);
  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::DocumentTab);
  EXPECT_EQ(selection.failure, TargetSurfaceFailure::None);
  EXPECT_FALSE(selection.window_process_is_launched_process);
}

TEST(WindowOwnershipTest, ReportsMissingWindowWhenTargetCreatesNoWindow) {
  const auto selection = SelectTargetSurface(std::span<const TargetWindowObservation>{}, 42, true);

  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::None);
  EXPECT_EQ(selection.failure, TargetSurfaceFailure::NewWindowNotFound);
  EXPECT_STREQ(TargetSurfaceFailureReason(selection.failure), "new-target-window-not-found");
}

TEST(WindowOwnershipTest, RejectsReusedWindowWithoutDocumentOwnership) {
  const std::array observations{
      TargetWindowObservation{
          .window_id = 1, .process_id = 7, .existed_before = true, .executable_matches = true},
  };

  const auto selection = SelectTargetSurface(observations, 42, true);

  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::None);
  EXPECT_EQ(selection.failure, TargetSurfaceFailure::DocumentOwnershipNotEstablished);
  EXPECT_STREQ(TargetSurfaceFailureReason(selection.failure),
               "target-document-ownership-not-established");
}

TEST(WindowOwnershipTest, ReportsMissingWindowWhenOnlyOtherExecutablesMatchWindowClass) {
  const std::array observations{
      TargetWindowObservation{
          .window_id = 1, .process_id = 7, .existed_before = true, .executable_matches = false},
  };

  const auto selection = SelectTargetSurface(observations, 42, true);

  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::None);
  EXPECT_EQ(selection.failure, TargetSurfaceFailure::NewWindowNotFound);
}

TEST(WindowOwnershipTest, RequiresTheTitleForEveryWayOfTakingAWindow) {
  const std::array observations{
      TargetWindowObservation{
          .window_id = 1, .process_id = 42, .executable_matches = true, .title_matches = false},
      TargetWindowObservation{
          .window_id = 2, .process_id = 7, .executable_matches = true, .title_matches = false},
      TargetWindowObservation{.window_id = 3,
                              .process_id = 7,
                              .existed_before = true,
                              .executable_matches = true,
                              .temporary_document_selected = true,
                              .title_matches = false},
  };
  EXPECT_EQ(SelectTargetSurface(observations, 42, true).ownership, TargetSurfaceOwnership::None);

  const std::array titled{
      observations[0],
      TargetWindowObservation{.window_id = 4, .process_id = 7, .executable_matches = true},
  };
  const auto selection = SelectTargetSurface(titled, 42, false);
  EXPECT_EQ(selection.ownership, TargetSurfaceOwnership::Window);
  EXPECT_EQ(selection.window_id, 4u);
}

TEST(ReadObservationTest, CensusCountsCharacterClassesWithoutKeepingText) {
  const auto census = CensusOf(L"にほんgoカ!");
  EXPECT_EQ(census.utf16_length, 7u);
  EXPECT_EQ(census.hiragana, 3u);
  EXPECT_EQ(census.ascii_letters, 2u);
  EXPECT_EQ(census.katakana, 1u);
  EXPECT_EQ(census.other, 1u);
}

TEST(ReadObservationTest, RelationIsAFixedLabelRelativeToTheTypedAscii) {
  EXPECT_EQ(ClassifyRelation(std::nullopt, "nihongo"), TextRelation::Absent);
  EXPECT_EQ(ClassifyRelation(std::wstring{}, "nihongo"), TextRelation::Empty);
  EXPECT_EQ(ClassifyRelation(std::wstring(L"NIHONGO"), "nihongo"), TextRelation::TypedAscii);
  EXPECT_EQ(ClassifyRelation(std::wstring(L"にほんご"), "nihongo"), TextRelation::Other);
  EXPECT_EQ(ClassifyRelation(std::wstring(L"nihon"), "nihongo"), TextRelation::Other);
  EXPECT_EQ(ClassifyRelation(std::wstring(L"nihongo"), ""), TextRelation::Other);
}

TEST(ReadObservationTest, TraceLinesNeverContainTheObservedText) {
  ReadTrace trace;
  const std::wstring sentinel = L"SECRETsentinel秘密";
  trace.RecordRead(ReadPhase::Judge, "ascii:7", 420, {sentinel, ReadSource::Value}, "nihongo");
  trace.RecordRead(ReadPhase::PostFailure, "vk:0x1B", 900, {sentinel + L"x", ReadSource::Value},
                   "nihongo");
  trace.RecordRead(ReadPhase::PostFailure, "vk:0x1B", 900, {std::nullopt, ReadSource::Text},
                   "nihongo");
  const auto lines = trace.Lines();
  ASSERT_EQ(lines.size(), 3u);
  for (const auto& line : lines) {
    EXPECT_EQ(line.find("SECRET"), std::string::npos);
    EXPECT_EQ(line.find("sentinel"), std::string::npos);
    for (const unsigned char ch : line) EXPECT_LT(ch, 0x80u);
  }
  EXPECT_EQ(lines[0],
            "read[0] phase=judge action=ascii:7 source=value t_ms=420 relation=other "
            "utf16_len=16 ascii_letters=14 hiragana=0 katakana=0 other=2 changed=n/a");
  EXPECT_NE(lines[1].find("phase=post-failure"), std::string::npos);
  EXPECT_NE(lines[1].find("changed=yes"), std::string::npos);
  EXPECT_NE(lines[2].find("source=text"), std::string::npos);
  EXPECT_NE(lines[2].find("relation=absent"), std::string::npos);
}

TEST(ReadObservationTest, FailureLogLinesCarryOnlyKeyCodesAndCountsForEveryInputAction) {
  const std::wstring sentinel = L"SECRETsentinel秘密";
  const std::string actions[] = {VirtualKeyAction(0x1B, false), VirtualKeyAction(0x0D, true),
                                 AsciiInputAction(7), UnicodeInputAction(sentinel.size())};
  EXPECT_EQ(actions[0], "vk:0x1B");
  EXPECT_EQ(actions[1], "mod+vk:0x0D");
  EXPECT_EQ(actions[2], "ascii:7");
  EXPECT_EQ(actions[3], "unicode:16");
  ReadTrace trace;
  for (const auto& action : actions) {
    trace.RecordRead(ReadPhase::Judge, action, 10, {sentinel, ReadSource::Value}, "nihongo");
    trace.RecordRead(ReadPhase::PostFailure, action, 20, {sentinel, ReadSource::Text}, "nihongo");
  }
  trace.RecordSettleSummary(false, 4, 1500);
  std::string everything;
  for (const auto& line : trace.Lines()) everything += line + "\n";
  EXPECT_EQ(everything.find("SECRET"), std::string::npos);
  EXPECT_EQ(everything.find("sentinel"), std::string::npos);
  for (const unsigned char ch : everything) EXPECT_LT(ch, 0x80u);
}

TEST(ReadObservationTest, ChangeDetectionIsTrackedPerSourceAndResetsWithTheCase) {
  ReadTrace trace;
  trace.RecordRead(ReadPhase::Judge, "", 1, {std::wstring(L"a"), ReadSource::Value}, "");
  trace.RecordRead(ReadPhase::Judge, "", 2, {std::wstring(L"a"), ReadSource::Value}, "");
  trace.RecordRead(ReadPhase::Judge, "", 3, {std::wstring(L"b"), ReadSource::Text}, "");
  auto lines = trace.Lines();
  EXPECT_NE(lines[1].find("changed=no"), std::string::npos);
  EXPECT_NE(lines[2].find("changed=n/a"), std::string::npos);
  trace.Clear();
  EXPECT_TRUE(trace.empty());
  trace.RecordRead(ReadPhase::Judge, "", 1, {std::wstring(L"b"), ReadSource::Value}, "");
  EXPECT_NE(trace.Lines()[0].find("changed=n/a"), std::string::npos);
  EXPECT_NE(trace.Lines()[0].find("action=none"), std::string::npos);
}

// DEV-2088: Edge では TextPattern が要素名（aria-label）を返す。Value が空を返したときに
// 要素名を本文として読むと、取り消された入力が残ったと誤判定する。
TEST(SelectReadTextTest, ValueOnlyKeepsAnEmptyValueAndNeverCallsTextPattern) {
  bool text_called = false;
  const auto read = SelectReadText(ReadSourcePolicy::ValueOnly, std::wstring{}, [&] {
    text_called = true;
    return std::optional<std::wstring>(L"element name");
  });
  EXPECT_FALSE(text_called);
  EXPECT_EQ(read.source, ReadSource::Value);
  ASSERT_TRUE(read.text);
  EXPECT_TRUE(read.text->empty());
}

TEST(SelectReadTextTest, ValueOnlyFallsBackToTextPatternOnlyWhenValueIsUnreadable) {
  const auto read = SelectReadText(ReadSourcePolicy::ValueOnly, std::nullopt,
                                   [] { return std::optional<std::wstring>(L"body"); });
  EXPECT_EQ(read.source, ReadSource::Text);
  EXPECT_EQ(read.text, L"body");
  const auto none = SelectReadText(ReadSourcePolicy::ValueOnly, std::nullopt,
                                   [] { return std::optional<std::wstring>(); });
  EXPECT_EQ(none.source, ReadSource::None);
  EXPECT_FALSE(none.text);
}

TEST(SelectReadTextTest, ValueOnlyReturnsNonEmptyValue) {
  const auto read = SelectReadText(ReadSourcePolicy::ValueOnly, std::wstring(L"a"), [] {
    ADD_FAILURE() << "TextPattern must not be read";
    return std::optional<std::wstring>();
  });
  EXPECT_EQ(read.source, ReadSource::Value);
  EXPECT_EQ(read.text, L"a");
}

// Auto は従来どおり（Notepad・VS Code の判定は変えない）。
TEST(SelectReadTextTest, AutoSwitchesToTextPatternWhenValueIsEmpty) {
  const auto read = SelectReadText(ReadSourcePolicy::Auto, std::wstring{},
                                   [] { return std::optional<std::wstring>(L"body"); });
  EXPECT_EQ(read.source, ReadSource::Text);
  EXPECT_EQ(read.text, L"body");
}

TEST(SelectReadTextTest, AutoKeepsEmptyValueWhenTextPatternIsUnavailable) {
  const auto read = SelectReadText(ReadSourcePolicy::Auto, std::wstring{},
                                   [] { return std::optional<std::wstring>(); });
  EXPECT_EQ(read.source, ReadSource::Value);
  ASSERT_TRUE(read.text);
  EXPECT_TRUE(read.text->empty());
}

TEST(SelectReadTextTest, AutoPrefersNonEmptyValue) {
  const auto read = SelectReadText(ReadSourcePolicy::Auto, std::wstring(L"v"), [] {
    ADD_FAILURE() << "TextPattern must not be read";
    return std::optional<std::wstring>();
  });
  EXPECT_EQ(read.source, ReadSource::Value);
  EXPECT_EQ(read.text, L"v");
}

TEST(TargetConfigLoaderTest, ParsesReadSourceAndClearWithKeyboardAndRejectsUnknownReadSource) {
  TemporaryDirectory temp;
  const auto path = temp.path() / "target.json";
  const std::string base(kTargetConfigJson);
  constexpr std::string_view kMarker = "\"require_new_window\": false";
  const auto marker = base.find(kMarker);
  ASSERT_NE(marker, std::string::npos);

  WriteFile(path, base);
  auto config = LoadTargetConfig(path);
  ASSERT_TRUE(config);
  EXPECT_EQ(config->read_source_policy, ReadSourcePolicy::Auto);
  EXPECT_FALSE(config->clear_with_keyboard);

  const auto with = [&](std::string_view extra) {
    std::string json = base;
    json.replace(marker, kMarker.size(), std::string(kMarker) + ", " + std::string(extra));
    return json;
  };
  WriteFile(path, with("\"read_source\": \"value\", \"clear_with_keyboard\": true"));
  config = LoadTargetConfig(path);
  ASSERT_TRUE(config);
  EXPECT_EQ(config->read_source_policy, ReadSourcePolicy::ValueOnly);
  EXPECT_TRUE(config->clear_with_keyboard);

  WriteFile(path, with("\"read_source\": \"auto\""));
  config = LoadTargetConfig(path);
  ASSERT_TRUE(config);
  EXPECT_EQ(config->read_source_policy, ReadSourcePolicy::Auto);

  WriteFile(path, with("\"read_source\": \"text\""));
  EXPECT_FALSE(LoadTargetConfig(path));

  // キーがあって文字列でない値（数値・真偽値・null・配列）も、黙って Auto にせず無効にする。
  for (const char* invalid : {"1", "true", "null", "[\"value\"]"}) {
    WriteFile(path, with(std::string("\"read_source\": ") + invalid));
    EXPECT_FALSE(LoadTargetConfig(path)) << invalid;
  }
}

class SettleReadsTest : public ::testing::Test {
 protected:
  SettleOutcome Run(const std::vector<std::optional<std::wstring>>& values,
                    const SettleOptions& options) {
    return SettleReads(
        options,
        [&] {
          const auto index = (std::min)(reads_, values.size() - 1);
          ++reads_;
          return ObservedRead{values[index], ReadSource::Value};
        },
        [&] { return now_ms_; }, [&](uint64_t milliseconds) { now_ms_ += milliseconds; },
        [&](const ObservedRead&) { ++observed_; });
  }

  size_t reads_{0};
  uint64_t now_ms_{0};
  unsigned observed_{0};
};

TEST_F(SettleReadsTest, StopsAfterTheRequiredConsecutiveIdenticalReads) {
  const auto outcome = Run({L"a", L"a", L"a", L"zzz"}, SettleOptions{3, 50, 1500});
  EXPECT_TRUE(outcome.stable);
  EXPECT_EQ(outcome.reads, 3u);
  EXPECT_EQ(observed_, 3u);
  EXPECT_EQ(now_ms_, 100u);
  EXPECT_EQ(outcome.last.text, std::optional<std::wstring>(L"a"));
}

TEST_F(SettleReadsTest, ChangedValueRestartsTheCountAndReturnsTheSettledValue) {
  const auto outcome =
      Run({L"nihongo", L"にほんご", L"にほんご", L"にほんご"}, SettleOptions{3, 50, 1500});
  EXPECT_TRUE(outcome.stable);
  EXPECT_EQ(outcome.reads, 4u);
  EXPECT_EQ(outcome.last.text, std::optional<std::wstring>(L"にほんご"));
}

TEST_F(SettleReadsTest, SettlesOnTheNewValueAfterOneChangeWithinTheCeiling) {
  const auto outcome = Run({L"a", L"b"}, SettleOptions{2, 100, 450});
  // a→b と変わったあと b が 2 回続くので 3 回目で安定する。
  EXPECT_TRUE(outcome.stable);
  EXPECT_EQ(outcome.reads, 3u);
  EXPECT_EQ(outcome.last.text, std::optional<std::wstring>(L"b"));
}

TEST_F(SettleReadsTest, GivesUpAsSoonAsTheElapsedTimeEqualsTheCeiling) {
  // 読み取りは 0 / 100 / 200 / 300 ms。4 回目の直後に経過が上限（300 ms）に達して打ち切る。
  const auto outcome =
      Run({L"a", L"b", L"c", L"d", L"e", L"f", L"g", L"h"}, SettleOptions{2, 100, 300});
  EXPECT_FALSE(outcome.stable);
  EXPECT_EQ(outcome.reads, 4u);
  EXPECT_EQ(now_ms_, 300u);
}

TEST_F(SettleReadsTest, ContinuesWhenTheElapsedTimeIsJustBelowTheCeiling) {
  // 上限が 301 ms なら 4 回目（300 ms）の後も続き、5 回目（400 ms）で打ち切る。
  const auto outcome =
      Run({L"a", L"b", L"c", L"d", L"e", L"f", L"g", L"h"}, SettleOptions{2, 100, 301});
  EXPECT_FALSE(outcome.stable);
  EXPECT_EQ(outcome.reads, 5u);
  EXPECT_EQ(now_ms_, 400u);
}

TEST_F(SettleReadsTest, TreatsUnreadableAsAValueAndNeverWaitsPastTheLastRead) {
  const auto outcome = Run({std::nullopt}, SettleOptions{2, 50, 1500});
  EXPECT_TRUE(outcome.stable);
  EXPECT_FALSE(outcome.last.text.has_value());
  EXPECT_EQ(now_ms_, 50u);
  const auto single = SettleReads(
      SettleOptions{0, 50, 1500}, [] { return ObservedRead{std::wstring(L"x"), ReadSource::Text}; },
      [] { return uint64_t{0}; }, [](uint64_t) {}, nullptr);
  EXPECT_TRUE(single.stable);
  EXPECT_EQ(single.reads, 1u);
}

}  // namespace
}  // namespace azookey::compat_test
