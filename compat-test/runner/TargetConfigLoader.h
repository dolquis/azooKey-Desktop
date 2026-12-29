#pragma once

#include <filesystem>
#include <optional>

#include "runner/CompatTypes.h"

namespace azookey::compat_test {

enum class ExecutableResolutionSource {
  ConfiguredPath,
  SearchPath,
  AppPaths,
  Unresolved,
};

struct ExecutableResolution {
  std::filesystem::path path;
  ExecutableResolutionSource source{ExecutableResolutionSource::Unresolved};
};

enum class ClearStrategy {
  EscapeOnly,
  ValueThenKeyboard,
  Keyboard,
};

bool IsValidTargetId(std::string_view id);
std::optional<TargetConfig> LoadTargetConfig(const std::filesystem::path& path);
ExecutableResolution ResolveExecutable(const std::filesystem::path& configured);
const char* ExecutableResolutionSourceName(ExecutableResolutionSource source);
std::filesystem::path CreateTemporaryDocument(const TargetConfig& target);
// Replaces {run_token} in the launch arguments and title_contains. LoadTargetConfig
// applies a token unique to this run.
void ApplyRunToken(TargetConfig& target, std::wstring_view token);
// Whether a process image can own a window of the target.
bool IsTargetImage(const std::filesystem::path& image, const TargetConfig& target);
bool IsTargetTitle(std::wstring_view title, const TargetConfig& target);
ClearStrategy SelectClearStrategy(const TargetConfig& target);

}  // namespace azookey::compat_test
