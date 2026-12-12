#include "runner/Scenario.h"

#include <algorithm>
#include <array>
#include <utility>

#include "azookey/ipc/Json.h"
#include "runner/CaseSelection.h"

namespace azookey::compat_test {
namespace {

constexpr std::wstring_view kKeySeparators = L" \t\r\n";

WORD Modifier(std::wstring_view name) {
  if (name == L"ctrl") return VK_CONTROL;
  if (name == L"shift") return VK_SHIFT;
  if (name == L"alt") return VK_MENU;
  return 0;
}

int HexDigit(wchar_t ch) {
  if (ch >= L'0' && ch <= L'9') return ch - L'0';
  if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
  return -1;
}

WORD VirtualKey(std::wstring_view name) {
  if (name.size() == 1) {
    const auto ch = name.front();
    if (ch >= L'a' && ch <= L'z') return static_cast<WORD>('A' + (ch - L'a'));
    if (ch >= L'0' && ch <= L'9') return static_cast<WORD>(ch);
  }
  if (name.size() == 5 && name.starts_with(L"vk_")) {
    const int high = HexDigit(name[3]);
    const int low = HexDigit(name[4]);
    if (high < 0 || low < 0) return 0;
    const int key = high * 16 + low;
    return key >= 0x08 && key <= 0xfe ? static_cast<WORD>(key) : WORD{0};
  }
  constexpr std::pair<std::wstring_view, WORD> named_keys[] = {
      {L"space", VK_SPACE},
      {L"enter", VK_RETURN},
      {L"esc", VK_ESCAPE},
      {L"escape", VK_ESCAPE},
      {L"tab", VK_TAB},
      {L"backspace", VK_BACK},
      {L"delete", VK_DELETE},
      {L"insert", VK_INSERT},
      {L"home", VK_HOME},
      {L"end", VK_END},
      {L"left", VK_LEFT},
      {L"right", VK_RIGHT},
      {L"up", VK_UP},
      {L"down", VK_DOWN},
      {L"pageup", VK_PRIOR},
      {L"pagedown", VK_NEXT},
      {L"convert", VK_CONVERT},
      {L"kanji", VK_KANJI},
      {L"nonconvert", VK_NONCONVERT},
      {L"f1", VK_F1},
      {L"f2", VK_F2},
      {L"f3", VK_F3},
      {L"f4", VK_F4},
      {L"f5", VK_F5},
      {L"f6", VK_F6},
      {L"f7", VK_F7},
      {L"f8", VK_F8},
      {L"f9", VK_F9},
      {L"f10", VK_F10},
      {L"f11", VK_F11},
      {L"f12", VK_F12},
  };
  for (const auto& [key_name, key] : named_keys) {
    if (name == key_name) return key;
  }
  return 0;
}

std::optional<ScenarioKey> ParseKey(std::wstring token) {
  for (auto& ch : token) {
    if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
  }
  std::wstring_view remaining = token;
  ScenarioKey key;
  for (auto plus = remaining.find(L'+'); plus != std::wstring_view::npos;
       plus = remaining.find(L'+')) {
    const WORD modifier = Modifier(remaining.substr(0, plus));
    if (!modifier || std::ranges::find(key.modifiers, modifier) != key.modifiers.end()) {
      return std::nullopt;
    }
    key.modifiers.push_back(modifier);
    remaining.remove_prefix(plus + 1);
  }
  key.virtual_key = VirtualKey(remaining);
  if (!key.virtual_key) return std::nullopt;
  return key;
}

std::optional<std::vector<ScenarioKey>> ParseKeys(std::wstring_view text) {
  std::vector<ScenarioKey> keys;
  for (auto start = text.find_first_not_of(kKeySeparators); start != std::wstring_view::npos;
       start = text.find_first_not_of(kKeySeparators)) {
    text.remove_prefix(start);
    const auto end = text.find_first_of(kKeySeparators);
    auto key = ParseKey(std::wstring(text.substr(0, end)));
    if (!key) return std::nullopt;
    keys.push_back(std::move(*key));
    if (end == std::wstring_view::npos) break;
    text.remove_prefix(end);
  }
  if (keys.empty()) return std::nullopt;
  return keys;
}

uint64_t CodePointCount(std::wstring_view text) {
  uint64_t count = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    ++count;
    if (text[i] >= 0xd800 && text[i] <= 0xdbff && i + 1 < text.size() && text[i + 1] >= 0xdc00 &&
        text[i + 1] <= 0xdfff) {
      ++i;
    }
  }
  return count;
}

}  // namespace

std::optional<RunnerOptions> ParseRunnerOptions(std::span<const std::wstring_view> arguments,
                                                std::string& error) {
  RunnerOptions options;
  std::optional<std::vector<ScenarioKey>> keys;
  std::optional<std::wstring> expected;
  error.clear();
  for (size_t i = 0; i < arguments.size(); ++i) {
    const std::wstring_view argument = arguments[i];
    if (argument == L"--help" || argument == L"-h") {
      options.help = true;
      return options;
    }
    if (argument == L"--settle-reads") {
      options.settle_reads = true;
      continue;
    }
    if (i + 1 == arguments.size()) return std::nullopt;
    const std::wstring_view value = arguments[++i];
    if (argument == L"--target") {
      options.target_path.emplace(value);
    } else if (argument == L"--output") {
      options.output_path = value;
    } else if (argument == L"--cases" || argument == L"--skip") {
      auto& destination = argument == L"--cases" ? options.requested_cases : options.skipped_cases;
      if (destination) {
        error = "--cases and --skip may each be given only once";
        return std::nullopt;
      }
      destination = ParseCaseIdList(value);
      if (!destination) {
        error = "Case lists must be comma-separated unique IDs such as C-001,C-004";
        return std::nullopt;
      }
    } else if (argument == L"--scenario") {
      if (keys) return std::nullopt;
      keys = ParseKeys(value);
      if (!keys) {
        error = "Invalid scenario key sequence";
        return std::nullopt;
      }
    } else if (argument == L"--expect") {
      if (expected) return std::nullopt;
      expected = value;
    } else {
      return std::nullopt;
    }
  }
  if (keys || expected) {
    if (!keys || !expected || options.requested_cases || options.skipped_cases ||
        options.settle_reads) {
      error =
          "--scenario and --expect are required together and cannot be used with "
          "--cases, --skip or --settle-reads";
      return std::nullopt;
    }
    options.scenario = ScenarioOptions{std::move(*keys), std::move(*expected)};
  }
  return options;
}

bool EvaluateScenario(std::optional<std::wstring_view> actual, std::wstring_view expected,
                      ScenarioReport& report) {
  report.expected_code_points = CodePointCount(expected);
  report.actual_code_points = actual ? std::optional{CodePointCount(*actual)} : std::nullopt;
  return actual && *actual == expected;
}

std::vector<std::string> ScenarioTipEvents(std::string_view json_lines, DWORD target_process_id) {
  constexpr std::array<std::string_view, 6> allowed = {
      "input_gate",          "candidate_ui_begin", "candidate_ui_begin_failed",
      "conversion_selected", "key_path_commit",    "key_path_terminated_commit"};
  std::vector<std::string> events;
  for (auto end = json_lines.find('\n'); end != std::string_view::npos;
       end = json_lines.find('\n')) {
    const auto record = ipc::json::Parse(json_lines.substr(0, end));
    json_lines.remove_prefix(end + 1);
    if (!record || record->GetString("component") != "tip" ||
        record->GetUInt("process_id") != target_process_id) {
      continue;
    }
    const auto event = record->GetString("event");
    if (event && std::ranges::find(allowed, *event) != allowed.end() &&
        std::ranges::find(events, *event) == events.end()) {
      events.emplace_back(*event);
    }
  }
  return events;
}

}  // namespace azookey::compat_test
