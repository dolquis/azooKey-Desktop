#include "runner/EditorFocus.h"

namespace azookey::compat_test {
namespace {

bool WaitForFocus(const EditorFocusActions& actions, bool focused) {
  for (int poll = 0; poll < kEditorFocusPolls; ++poll) {
    if (actions.editor_has_focus() == focused) return true;
    actions.wait();
  }
  return false;
}

}  // namespace

RefocusOutcome RefocusEditor(const EditorFocusActions& actions, bool keep_if_focused) {
  if (keep_if_focused && WaitForFocus(actions, true)) return RefocusOutcome::Kept;
  actions.set_focus();
  if (!WaitForFocus(actions, true)) return RefocusOutcome::EditorNotFocused;
  if (!actions.press_tab()) return RefocusOutcome::TabNotSent;
  // A Tab that did not leave the editor was taken by the page or the IME, so there was
  // no round trip to restore anything.
  if (!WaitForFocus(actions, false)) return RefocusOutcome::TabStayed;
  if (!actions.press_shift_tab()) return RefocusOutcome::ShiftTabNotSent;
  if (!WaitForFocus(actions, true)) return RefocusOutcome::NotReturned;
  return RefocusOutcome::Refocused;
}

bool IsRefocused(RefocusOutcome outcome) {
  return outcome == RefocusOutcome::Kept || outcome == RefocusOutcome::Refocused;
}

const char* RefocusOutcomeText(RefocusOutcome outcome) {
  switch (outcome) {
    case RefocusOutcome::Kept:
      return "kept";
    case RefocusOutcome::Refocused:
      return "refocused";
    case RefocusOutcome::EditorNotFocused:
      return "the editor did not take the focus";
    case RefocusOutcome::TabNotSent:
      return "Tab was not sent";
    case RefocusOutcome::TabStayed:
      return "Tab did not leave the editor";
    case RefocusOutcome::ShiftTabNotSent:
      return "Shift+Tab was not sent";
    case RefocusOutcome::NotReturned:
      return "Shift+Tab did not return to the editor";
  }
  return "unknown";
}

}  // namespace azookey::compat_test
