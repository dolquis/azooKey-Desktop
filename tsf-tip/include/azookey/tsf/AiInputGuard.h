#pragma once
#include <msctf.h>
#include <windows.h>

#include <optional>
#include <string>
#include <string_view>

namespace azookey::tsf {
// How a context classifies for privacy. `Unknown` is "could not tell", which
// the two axes read differently: the AI axis refuses it except for an absent
// scope property (spec section 4.3), and the secure axis needs a positive signal.
// `Private` is IS_PRIVATE: the app asks not to learn, but the field is not
// known to be a password (Chromium sends it for incognito fields too).
enum class InputScopeClass { Unknown, Password, Private, Normal };

// Why the TSF probe ended where it did. Logged next to the classification so a
// field report can tell "the app gave no scope" from "the app gave IS_DEFAULT".
// SessionFailed: the read session was refused, deferred, or had no selection.
// NoProperty: GUID_PROP_INPUTSCOPE is absent, or its value is VT_EMPTY after
// GetValue succeeded or returned E_FAIL.
// ReadFailed: the property lookup or scope read failed in any other way.
// Skipped: a disabled context or a password-styled window already decided.
enum class InputScopeProbeStatus {
  NoContext,
  SessionFailed,
  NoProperty,
  ReadFailed,
  Empty,
  Read,
  Skipped,
};

// M67 (app-profile-spec §13.2): the kind of field the scope values name. The
// probe takes the first value in the app's order that the §13.2 table lists;
// values outside it (IS_DEFAULT, password, PIN, IS_PRIVATE, ...) name no kind.
enum class InputScopeField { None, Url, Email, Number, AlphanumericHalfWidth, Search };

// One InputScope value (an int so this header need not include inputscope.h,
// whose GUIDs AiInputGuard.cpp defines).
InputScopeField InputScopeFieldOf(int scope) noexcept;
// The URL, mail, number/telephone and half-width alphanumeric groups: start in
// the alphanumeric mode and suppress bracket pairing.
bool StartsInAlphanumericMode(InputScopeField field) noexcept;
// Those groups and the search group suppress automatic punctuation.
bool SuppressesAutoPunctuation(InputScopeField field) noexcept;
std::string_view InputScopeFieldName(InputScopeField field) noexcept;

struct InputScopeProbe {
  InputScopeClass classification{InputScopeClass::Unknown};
  InputScopeProbeStatus status{InputScopeProbeStatus::NoContext};
  // The InputScope enum values as decimal, comma separated. Never field text.
  std::string scopes;
  // Preserve IS_PRIVATE independently when a password/PIN scope also exists.
  bool private_scope{false};
  // From the same values as the classification. M46 never reads it.
  InputScopeField field{InputScopeField::None};
  // What ITfReadOnlyProperty::GetValue returned; empty when it was not called.
  std::optional<HRESULT> value_result;
};

// Win32 half: the focus window's class name and ES_PASSWORD style.
InputScopeClass ClassifyFocusWindow(HWND focus);
// TSF half: GUID_PROP_INPUTSCOPE read with the supplied edit cookie, or through
// a synchronous read-only session when called outside an edit session.
// Depends only on the context and client id, so a mock context can drive it.
InputScopeProbe ProbeInputScope(ITfContext* context, TfClientId client_id,
                                std::optional<TfEditCookie> edit_cookie = std::nullopt);
InputScopeClass ClassifyInputScope(ITfContext* context, TfClientId client_id);
// GUID_COMPARTMENT_KEYBOARD_DISABLED or GUID_COMPARTMENT_EMPTYCONTEXT set on the
// context. Chromium sets both on its password-field context; TSF still calls
// the key sinks, so the TIP itself must leave such a context alone. A context
// whose compartments cannot be read is not disabled.
bool IsContextKeyboardDisabled(ITfContext* context);

struct InputGateDecision {
  bool ai_allowed{false};
  bool secure{false};
  bool learning_allowed{true};
  // Probe results behind the decision, for diagnostics only.
  bool keyboard_disabled{false};
  InputScopeClass focus{InputScopeClass::Unknown};
  InputScopeProbe scope;
};

// Compose the classifications and account for an absent scope property on the AI axis.
InputGateDecision CombineInputGate(InputScopeClass focus, InputScopeClass scope,
                                   InputScopeProbeStatus status = InputScopeProbeStatus::NoContext);

// Owner-thread only. No UIA or network calls. Probes the context compartments,
// the focus window and the input scope once each, then derives every axis from
// that one probe. Set probe_password_scope when automatic secure is disabled
// so password-styled focus does not hide IS_PRIVATE's independent learning ban.
InputGateDecision EvaluateInputGate(ITfContext* context, TfClientId client_id,
                                    std::optional<TfEditCookie> edit_cookie = std::nullopt,
                                    bool probe_password_scope = false);

#ifdef AZOOKEY_TSF_TESTING
// Test processes may have no focus window. Keep the override on the owner
// thread and restore it on every exit without changing the desktop focus.
class ScopedFocusClassificationForTest final {
 public:
  explicit ScopedFocusClassificationForTest(InputScopeClass classification);
  ~ScopedFocusClassificationForTest();
  ScopedFocusClassificationForTest(const ScopedFocusClassificationForTest&) = delete;
  ScopedFocusClassificationForTest& operator=(const ScopedFocusClassificationForTest&) = delete;

 private:
  std::optional<InputScopeClass> previous_;
};
#endif

std::string_view InputScopeClassName(InputScopeClass value) noexcept;
std::string_view InputScopeProbeStatusName(InputScopeProbeStatus value) noexcept;
}  // namespace azookey::tsf
