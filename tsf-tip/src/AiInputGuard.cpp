#include "azookey/tsf/AiInputGuard.h"

#include <initguid.h>
#include <inputscope.h>
#include <wrl/client.h>

#include <new>
#include <string>
#include <utility>

#include "azookey/tsf/TipRuntimeLog.h"

namespace azookey::tsf {
namespace {
using Microsoft::WRL::ComPtr;
class ScopeSession final : public ITfEditSession {
 public:
  explicit ScopeSession(ITfContext* value) : context(value) {}
  STDMETHODIMP QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != IID_IUnknown && id != IID_ITfEditSession) return E_NOINTERFACE;
    *out = static_cast<ITfEditSession*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
  STDMETHODIMP_(ULONG) Release() override {
    const auto left = InterlockedDecrement(&refs);
    if (!left) delete this;
    return left;
  }
  STDMETHODIMP DoEditSession(TfEditCookie cookie) override {
    if (!context) return E_FAIL;
    TF_SELECTION selection{};
    ULONG fetched = 0;
    if (FAILED(context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &fetched)) ||
        fetched != 1 || !selection.range)
      return E_FAIL;
    ComPtr<ITfRange> range;
    range.Attach(selection.range);
    ComPtr<ITfReadOnlyProperty> property;
    const auto property_result = context->GetAppProperty(GUID_PROP_INPUTSCOPE, &property);
    if (property_result == E_NOTIMPL || (SUCCEEDED(property_result) && !property)) {
      probe.status = InputScopeProbeStatus::NoProperty;
      return E_FAIL;
    }
    probe.status = InputScopeProbeStatus::ReadFailed;
    if (FAILED(property_result)) return E_FAIL;
    VARIANT value;
    VariantInit(&value);
    const auto result = property->GetValue(cookie, range.Get(), &value);
    probe.value_result = result;
    // A WinUI 3 TextBox answers E_FAIL with VT_EMPTY when it names no scope and
    // succeeds once it names one; Notepad's body answers the same E_FAIL
    // (DEV-2735). Any other failure stays ReadFailed.
    if ((SUCCEEDED(result) || result == E_FAIL) && value.vt == VT_EMPTY) {
      probe.status = InputScopeProbeStatus::NoProperty;
      return E_FAIL;
    }
    ComPtr<ITfInputScope> scope;
    const bool scope_read = SUCCEEDED(result) && value.vt == VT_UNKNOWN && value.punkVal &&
                            SUCCEEDED(value.punkVal->QueryInterface(IID_PPV_ARGS(&scope)));
    VariantClear(&value);
    if (!scope_read || !scope) return E_FAIL;
    InputScope* scopes = nullptr;
    UINT count = 0;
    // A provider may break the contract and report values without an array.
    if (FAILED(scope->GetInputScopes(&scopes, &count)) || (count > 0 && !scopes)) return E_FAIL;
    // An empty scope set says nothing about the field, so it stays Unknown.
    probe.status = count > 0 ? InputScopeProbeStatus::Read : InputScopeProbeStatus::Empty;
    bool password = false;
    bool private_scope = false;
    try {
      for (UINT i = 0; i < count; ++i) {
        if (scopes[i] == IS_PASSWORD || scopes[i] == IS_NUMERIC_PASSWORD ||
            scopes[i] == IS_NUMERIC_PIN || scopes[i] == IS_ALPHANUMERIC_PIN ||
            scopes[i] == IS_ALPHANUMERIC_PIN_SET)
          password = true;
        // Chromium marks password fields IS_PRIVATE, never IS_PASSWORD.
        if (scopes[i] == IS_PRIVATE) private_scope = true;
        // M67: the first listed value in the app's order names the field.
        if (probe.field == InputScopeField::None)
          probe.field = InputScopeFieldOf(static_cast<int>(scopes[i]));
        if (i < kMaxLoggedScopes) {
          if (i) probe.scopes += ',';
          probe.scopes += std::to_string(static_cast<int>(scopes[i]));
        }
      }
    } catch (const std::bad_alloc&) {
      CoTaskMemFree(scopes);
      probe.status = InputScopeProbeStatus::SessionFailed;
      probe.field = InputScopeField::None;
      LogComBoundaryException("ScopeSession::DoEditSession", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      CoTaskMemFree(scopes);
      probe.status = InputScopeProbeStatus::SessionFailed;
      probe.field = InputScopeField::None;
      LogComBoundaryException("ScopeSession::DoEditSession", E_FAIL);
      return E_FAIL;
    }
    CoTaskMemFree(scopes);
    probe.private_scope = private_scope;
    if (password)
      probe.classification = InputScopeClass::Password;
    else if (private_scope)
      probe.classification = InputScopeClass::Private;
    else if (count > 0)
      probe.classification = InputScopeClass::Normal;
    return S_OK;
  }
  static constexpr UINT kMaxLoggedScopes = 8;
  InputScopeProbe probe{InputScopeClass::Unknown, InputScopeProbeStatus::SessionFailed, {}};
  ITfContext* context;

 private:
  LONG refs{1};
};

HWND FocusWindow() {
  GUITHREADINFO info{sizeof(info)};
  if (!GetGUIThreadInfo(GetCurrentThreadId(), &info)) return nullptr;
  return info.hwndFocus;
}

#ifdef AZOOKEY_TSF_TESTING
thread_local std::optional<InputScopeClass> g_focus_classification_for_test;
#endif
}  // namespace

#ifdef AZOOKEY_TSF_TESTING
ScopedFocusClassificationForTest::ScopedFocusClassificationForTest(InputScopeClass classification)
    : previous_(g_focus_classification_for_test) {
  g_focus_classification_for_test = classification;
}

ScopedFocusClassificationForTest::~ScopedFocusClassificationForTest() {
  g_focus_classification_for_test = previous_;
}
#endif

InputScopeField InputScopeFieldOf(int scope) noexcept {
  switch (scope) {
    case IS_URL:
      return InputScopeField::Url;
    case IS_EMAIL_USERNAME:
    case IS_EMAIL_SMTPEMAILADDRESS:
    case IS_EMAILNAME_OR_ADDRESS:
      return InputScopeField::Email;
    case IS_DIGITS:
    case IS_NUMBER:
    case IS_TELEPHONE_FULLTELEPHONENUMBER:
    case IS_TELEPHONE_COUNTRYCODE:
    case IS_TELEPHONE_AREACODE:
    case IS_TELEPHONE_LOCALNUMBER:
      return InputScopeField::Number;
    case IS_ALPHANUMERIC_HALFWIDTH:
      return InputScopeField::AlphanumericHalfWidth;
    case IS_SEARCH:
    case IS_SEARCH_INCREMENTAL:
      return InputScopeField::Search;
    default:
      return InputScopeField::None;
  }
}

bool StartsInAlphanumericMode(InputScopeField field) noexcept {
  return field != InputScopeField::None && field != InputScopeField::Search;
}

bool SuppressesAutoPunctuation(InputScopeField field) noexcept {
  return field != InputScopeField::None;
}

std::string_view InputScopeFieldName(InputScopeField field) noexcept {
  switch (field) {
    case InputScopeField::Url:
      return "url";
    case InputScopeField::Email:
      return "email";
    case InputScopeField::Number:
      return "number";
    case InputScopeField::AlphanumericHalfWidth:
      return "alphanumeric";
    case InputScopeField::Search:
      return "search";
    case InputScopeField::None:
      break;
  }
  return "none";
}

InputScopeClass ClassifyFocusWindow(HWND focus) {
  if (!focus) return InputScopeClass::Unknown;
  wchar_t name[32]{};
  if (!GetClassNameW(focus, name, 32)) return InputScopeClass::Unknown;
  if ((_wcsicmp(name, L"Edit") == 0 || _wcsnicmp(name, L"RichEdit", 8) == 0) &&
      (GetWindowLongPtrW(focus, GWL_STYLE) & ES_PASSWORD))
    return InputScopeClass::Password;
  return InputScopeClass::Normal;
}

InputScopeProbe ProbeInputScope(ITfContext* context, TfClientId client_id,
                                std::optional<TfEditCookie> edit_cookie) {
  if (!context) return {};
  ComPtr<ScopeSession> session;
  session.Attach(new (std::nothrow) ScopeSession(context));
  if (!session) return {InputScopeClass::Unknown, InputScopeProbeStatus::SessionFailed, {}};
  if (edit_cookie) {
    // A queued commit already owns an edit session; never request a nested lock.
    (void)session->DoEditSession(*edit_cookie);
    return std::move(session->probe);
  }
  HRESULT executed = E_FAIL;
  const auto result =
      context->RequestEditSession(client_id, session.Get(), TF_ES_SYNC | TF_ES_READ, &executed);
  session->context = nullptr;  // Never retain a raw context if an app delays the session.
  if (FAILED(result) || executed != S_OK) {
    auto failed = std::move(session->probe);
    failed.classification = InputScopeClass::Unknown;
    failed.field = InputScopeField::None;
    // A session the app deferred or refused never reached the property.
    if (FAILED(result) || executed == TF_S_ASYNC)
      failed.status = InputScopeProbeStatus::SessionFailed;
    return failed;
  }
  return std::move(session->probe);
}

InputScopeClass ClassifyInputScope(ITfContext* context, TfClientId client_id) {
  return ProbeInputScope(context, client_id).classification;
}

bool IsContextKeyboardDisabled(ITfContext* context) {
  if (!context) return false;
  ComPtr<ITfCompartmentMgr> manager;
  if (FAILED(context->QueryInterface(IID_PPV_ARGS(&manager))) || !manager) return false;
  for (const GUID* id : {&GUID_COMPARTMENT_KEYBOARD_DISABLED, &GUID_COMPARTMENT_EMPTYCONTEXT}) {
    ComPtr<ITfCompartment> compartment;
    if (FAILED(manager->GetCompartment(*id, &compartment)) || !compartment) continue;
    VARIANT value;
    VariantInit(&value);
    const bool set =
        SUCCEEDED(compartment->GetValue(&value)) && value.vt == VT_I4 && value.lVal != 0;
    VariantClear(&value);
    if (set) return true;
  }
  return false;
}

InputGateDecision CombineInputGate(InputScopeClass focus, InputScopeClass scope,
                                   InputScopeProbeStatus status) {
  InputGateDecision decision;
  decision.focus = focus;
  decision.scope.classification = scope;
  decision.scope.status = status;
  if (focus == InputScopeClass::Password) {
    decision.secure = true;
    decision.learning_allowed = false;
    return decision;
  }
  // An absent property counts as normal for AI only. Unreadable scopes fail closed.
  decision.ai_allowed =
      focus == InputScopeClass::Normal &&
      (scope == InputScopeClass::Normal ||
       (scope == InputScopeClass::Unknown && status == InputScopeProbeStatus::NoProperty));
  decision.secure = scope == InputScopeClass::Password;
  decision.learning_allowed = !decision.secure && scope != InputScopeClass::Private;
  return decision;
}

InputGateDecision EvaluateInputGate(ITfContext* context, TfClientId client_id,
                                    std::optional<TfEditCookie> edit_cookie,
                                    bool probe_password_scope) {
  // A context the app disabled for keyboard input is Chromium's password field;
  // that is answer enough, so skip the window and the edit session.
  if (IsContextKeyboardDisabled(context)) {
    auto decision = CombineInputGate(InputScopeClass::Unknown, InputScopeClass::Unknown);
    decision.secure = true;
    decision.learning_allowed = false;
    decision.keyboard_disabled = true;
    decision.scope.status = InputScopeProbeStatus::Skipped;
    return decision;
  }
  auto focus = ClassifyFocusWindow(FocusWindow());
#ifdef AZOOKEY_TSF_TESTING
  if (g_focus_classification_for_test) focus = *g_focus_classification_for_test;
#endif
  // Automatic secure already withholds learning. With it disabled, inspect
  // the scope even for password focus so IS_PRIVATE can still forbid learning.
  if (focus == InputScopeClass::Password && !probe_password_scope) {
    auto decision = CombineInputGate(focus, InputScopeClass::Unknown);
    decision.scope.status = InputScopeProbeStatus::Skipped;
    return decision;
  }
  auto scope = ProbeInputScope(context, client_id, edit_cookie);
  auto decision = CombineInputGate(focus, scope.classification, scope.status);
  decision.scope = std::move(scope);
  return decision;
}

std::string_view InputScopeClassName(InputScopeClass value) noexcept {
  switch (value) {
    case InputScopeClass::Password:
      return "password";
    case InputScopeClass::Private:
      return "private";
    case InputScopeClass::Normal:
      return "normal";
    case InputScopeClass::Unknown:
      break;
  }
  return "unknown";
}

std::string_view InputScopeProbeStatusName(InputScopeProbeStatus value) noexcept {
  switch (value) {
    case InputScopeProbeStatus::SessionFailed:
      return "session_failed";
    case InputScopeProbeStatus::NoProperty:
      return "no_property";
    case InputScopeProbeStatus::ReadFailed:
      return "read_failed";
    case InputScopeProbeStatus::Empty:
      return "empty";
    case InputScopeProbeStatus::Read:
      return "read";
    case InputScopeProbeStatus::Skipped:
      return "skipped";
    case InputScopeProbeStatus::NoContext:
      break;
  }
  return "no_context";
}
}  // namespace azookey::tsf
