#include "runner/ReportWriter.h"

#include <Windows.h>

#include <cctype>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <system_error>

#include "azookey/ipc/Json.h"
#include "runner/Scenario.h"
#include "runner/TargetConfigLoader.h"

namespace azookey::compat_test {
namespace {

std::string SafeReasonCode(std::string_view reason) {
  if (reason.empty()) return "none";
  for (const unsigned char ch : reason) {
    if (!(std::islower(ch) || std::isdigit(ch) || ch == '-')) {
      return "redacted-detail";
    }
  }
  return std::string(reason);
}

std::string RelativeFailurePath(const std::filesystem::path& output_directory,
                                const std::filesystem::path& failure_directory) {
  if (failure_directory.empty()) return {};
  std::error_code ec;
  const auto relative = std::filesystem::relative(failure_directory, output_directory, ec);
  return ec ? std::string{} : relative.generic_string();
}

std::string TimestampForDirectory() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  std::tm local{};
  localtime_s(&local, &time);
  std::ostringstream out;
  out << std::put_time(&local, "%Y%m%d-%H%M%S");
  return out.str();
}

bool WriteTextFile(const std::filesystem::path& path, const std::string& text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) return false;
  stream.write(text.data(), static_cast<std::streamsize>(text.size()));
  return stream.good();
}

azookey::ipc::json::Array ToJsonArray(const std::vector<std::string>& values) {
  return azookey::ipc::json::Array(values.begin(), values.end());
}

std::string JoinCaseIds(const std::vector<std::string>& ids) {
  std::string joined;
  for (const auto& id : ids) {
    if (!joined.empty()) joined += ", ";
    joined += id;
  }
  return joined;
}

bool EnsureOutputSubdirectories(const std::filesystem::path& output_directory) {
  std::error_code ec;
  std::filesystem::create_directories(output_directory / "screenshots", ec);
  if (ec) return false;
  std::filesystem::create_directories(output_directory / "failures", ec);
  return !ec;
}

}  // namespace

const char* ResultStatusName(ResultStatus status) {
  switch (status) {
    case ResultStatus::Pass:
      return "pass";
    case ResultStatus::Fail:
      return "fail";
    case ResultStatus::FailingSkip:
      return "failing-skip";
  }
  return "failing-skip";
}

std::filesystem::path CreateTimestampedOutputDirectory() {
  return std::filesystem::current_path() / ("compat-report-" + TimestampForDirectory());
}

bool PrepareOutputDirectory(const std::filesystem::path& output_directory) {
  std::error_code ec;
  if (std::filesystem::exists(output_directory, ec)) {
    if (ec || !std::filesystem::is_directory(output_directory, ec) || ec) return false;
    if (std::filesystem::directory_iterator(output_directory, ec) !=
        std::filesystem::directory_iterator()) {
      return false;
    }
    if (ec) return false;
  }
  return EnsureOutputSubdirectories(output_directory);
}

ReportSummary SummarizeResults(const std::vector<CaseResult>& results) {
  ReportSummary summary;
  for (const auto& result : results) {
    switch (result.status) {
      case ResultStatus::Pass:
        ++summary.passed;
        break;
      case ResultStatus::Fail:
        ++summary.failed;
        break;
      case ResultStatus::FailingSkip:
        ++summary.failing_skipped;
        break;
    }
  }
  return summary;
}

bool WriteReports(const std::filesystem::path& output_directory, const TargetConfig& target,
                  const std::vector<CaseResult>& results, const CasePlan& plan,
                  const ScenarioReport* scenario) {
  if (!IsValidTargetId(target.id)) return false;
  if (!EnsureOutputSubdirectories(output_directory)) return false;

  const auto summary = SummarizeResults(results);
  const char* outcome = summary.failed > 0            ? "FAIL"
                        : summary.failing_skipped > 0 ? "FAILING SKIP"
                                                      : "PASS";
  azookey::ipc::json::Array json_results;
  std::ostringstream markdown;
  markdown << "<!-- azookey-compat-report:" << target.id << " -->\n"
           << "## Compatibility test (`" << target.id << "`)\n\n"
           << "**Outcome: " << outcome << "**\n\n"
           << "| Result | Count |\n"
           << "|---|---:|\n"
           << "| Pass | " << summary.passed << " |\n"
           << "| Fail | " << summary.failed << " |\n"
           << "| Failing skip | " << summary.failing_skipped << " |\n\n";
  if (!plan.excluded.empty()) {
    markdown << "Excluded cases (not run): " << JoinCaseIds(plan.excluded) << "\n\n";
  }
  if (!plan.prerequisites_added.empty()) {
    markdown << "Prerequisite cases added: " << JoinCaseIds(plan.prerequisites_added) << "\n\n";
  }
  if (plan.baseline_case_excluded) {
    markdown << "Baseline case " << kBaselineCaseId
             << " was excluded, so the cases that depend on it are failing-skip.\n\n";
  }
  markdown << "<details>\n"
           << "<summary>Case details</summary>\n\n"
           << "| Case | Result | Reason | Duration (ms) | Artifact |\n"
           << "|---|---|---|---:|---|\n";

  for (const auto& result : results) {
    const std::string reason = SafeReasonCode(result.reason_code);
    const std::string artifact = RelativeFailurePath(output_directory, result.failure_directory);
    azookey::ipc::json::Object item;
    item.emplace("id", result.id);
    item.emplace("status", ResultStatusName(result.status));
    item.emplace("reason_code", reason);
    item.emplace("duration_ms", result.duration_ms);
    if (!artifact.empty()) item.emplace("artifact", artifact);
    if (scenario && result.id == kScenarioId) {
      item.emplace("actual", "***redacted***");
      item.emplace("expected", "***redacted***");
      item.emplace("actual_available", scenario->actual_code_points.has_value());
      azookey::ipc::json::Value actual_count;
      if (scenario->actual_code_points) {
        actual_count = azookey::ipc::json::Value(*scenario->actual_code_points);
      }
      item.emplace("actual_code_points", std::move(actual_count));
      item.emplace("expected_code_points", scenario->expected_code_points);
      item.emplace("tip_events", ToJsonArray(scenario->tip_events));
    }
    json_results.emplace_back(std::move(item));

    markdown << "| " << result.id << " | " << ResultStatusName(result.status) << " | " << reason
             << " | " << result.duration_ms << " | ";
    if (!artifact.empty()) markdown << "`" << artifact << "`";
    markdown << " |\n";
  }
  markdown << "\n</details>\n";

  azookey::ipc::json::Object json_summary;
  json_summary.emplace("pass", static_cast<uint64_t>(summary.passed));
  json_summary.emplace("fail", static_cast<uint64_t>(summary.failed));
  json_summary.emplace("failing_skip", static_cast<uint64_t>(summary.failing_skipped));

  azookey::ipc::json::Object json_target;
  json_target.emplace("id", target.id);
  json_target.emplace("display_name", target.display_name);
  json_target.emplace("app_id", target.app_id);
  json_target.emplace("automation_level", target.automation_level);

  azookey::ipc::json::Object json_selection;
  json_selection.emplace("executed", ToJsonArray(plan.executed));
  json_selection.emplace("excluded", ToJsonArray(plan.excluded));
  json_selection.emplace("prerequisites_added", ToJsonArray(plan.prerequisites_added));
  json_selection.emplace("baseline_case_excluded", plan.baseline_case_excluded);

  azookey::ipc::json::Object root;
  root.emplace("schema_version", 1);
  root.emplace("target", std::move(json_target));
  root.emplace("case_selection", std::move(json_selection));
  root.emplace("summary", std::move(json_summary));
  root.emplace("results", std::move(json_results));

  const std::string json =
      azookey::ipc::json::Stringify(azookey::ipc::json::Value(std::move(root))) + "\n";
  return WriteTextFile(output_directory / "report.json", json) &&
         WriteTextFile(output_directory / "report.md", markdown.str());
}

}  // namespace azookey::compat_test
