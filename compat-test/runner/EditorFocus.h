#pragma once

#include <functional>
#include <optional>

namespace azookey::compat_test {

// In Edge, an editor focused through UI Automation SetFocus gets committed text but not
// composition text. Leaving it with Tab and coming back with Shift+Tab restores the
// composition (workarounds.refocus_with_tab).
struct EditorFocusActions {
  // nullopt when the focus cannot be read. That confirms neither leaving nor returning.
  std::function<std::optional<bool>()> editor_has_focus;
  std::function<void()> set_focus;
  std::function<bool()> press_tab;
  std::function<bool()> press_shift_tab;
  // Waits one polling interval.
  std::function<void()> wait;
};

enum class RefocusOutcome {
  Kept,
  Refocused,
  EditorNotFocused,
  TabNotSent,
  TabStayed,
  ShiftTabNotSent,
  NotReturned,
};

// How many times each focus change is polled before it counts as not happening.
inline constexpr int kEditorFocusPolls = 20;

// Focuses the editor and takes it through Tab and Shift+Tab. The editor may be typed
// into only when IsRefocused() holds for the result.
// keep_if_focused: an earlier round trip succeeded, so an editor that still has the focus
// is left alone. Another SetFocus may undo the round trip, and a Tab during a
// composition goes to the IME.
RefocusOutcome RefocusEditor(const EditorFocusActions& actions, bool keep_if_focused);

bool IsRefocused(RefocusOutcome outcome);
const char* RefocusOutcomeText(RefocusOutcome outcome);

}  // namespace azookey::compat_test
