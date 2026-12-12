#pragma once

#include <filesystem>
#include <span>

#include "runner/CompatTypes.h"

namespace azookey::compat_test {

inline constexpr char kScenarioId[] = "scenario";

struct ScenarioKey {
  WORD virtual_key{};
  std::vector<WORD> modifiers;
};

struct ScenarioOptions {
  std::vector<ScenarioKey> keys;
  std::wstring expected;
};

struct RunnerOptions {
  std::optional<std::filesystem::path> target_path;
  std::filesystem::path output_path;
  std::optional<std::vector<std::string>> requested_cases;
  std::optional<std::vector<std::string>> skipped_cases;
  std::optional<ScenarioOptions> scenario;
  bool settle_reads{false};
  bool help{false};
};

std::optional<RunnerOptions> ParseRunnerOptions(std::span<const std::wstring_view> arguments,
                                                std::string& error);

struct ScenarioReport {
  std::optional<uint64_t> actual_code_points;
  uint64_t expected_code_points{};
  std::vector<std::string> tip_events;
};

bool EvaluateScenario(std::optional<std::wstring_view> actual, std::wstring_view expected,
                      ScenarioReport& report);
std::vector<std::string> ScenarioTipEvents(std::string_view json_lines, DWORD target_process_id);

}  // namespace azookey::compat_test
