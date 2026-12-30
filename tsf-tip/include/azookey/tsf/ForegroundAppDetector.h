#pragma once

#include <Windows.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "azookey/core/BracketSettings.h"

namespace azookey::tsf {

// Owner-thread only. Never reads window titles, and returns no directory of the executable.
class ForegroundAppDetector final {
 public:
  core::ForegroundApp Get();
  // The executable name alone, empty when it is unknown. It cannot change while
  // the process lives, so this asks Windows once and never about a window.
  std::string ProcessName();
  void Invalidate() { cached_ = {}; }
#ifdef AZOOKEY_TSF_TESTING
  void SetForTest(core::ForegroundApp app) { test_app_ = std::move(app); }
#endif
 private:
  bool LoadProcessName();
  core::ForegroundApp cached_;
#ifdef AZOOKEY_TSF_TESTING
  std::optional<core::ForegroundApp> test_app_;
#endif
};

bool WindowsAppNameEqual(std::string_view left, std::string_view right);
}  // namespace azookey::tsf
