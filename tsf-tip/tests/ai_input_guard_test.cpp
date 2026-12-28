// Covers the privacy gate in front of AI cleanup and of M46 learning
// suppression. The gate decides whether a keystroke may leave the TIP, so a
// silent regression from fail-closed to fail-open is exactly the kind of defect
// no manual pass would notice (DEV-1125).
#include <gtest/gtest.h>
#include <initguid.h>
#include <inputscope.h>
#include <msctf.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "azookey/core/SecureApps.h"
#include "azookey/tsf/AiInputGuard.h"
#include "azookey/tsf/ForegroundAppDetector.h"
#include "azookey/tsf/TextService.h"

namespace {
using azookey::tsf::ClassifyFocusWindow;
using azookey::tsf::ClassifyInputScope;
using azookey::tsf::CombineInputGate;
using azookey::tsf::EvaluateInputGate;
using azookey::tsf::InputScopeClass;
using azookey::tsf::InputScopeProbeStatus;
using azookey::tsf::InputScopeProbeStatusName;
using azookey::tsf::ScopedFocusClassificationForTest;
using Microsoft::WRL::ComPtr;

class FakeRange final : public ITfRange {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfRange) return E_NOINTERFACE;
    *out = static_cast<ITfRange*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }
  STDMETHODIMP GetText(TfEditCookie, DWORD, WCHAR*, ULONG, ULONG* length) override {
    if (length) *length = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP SetText(TfEditCookie, DWORD, const WCHAR*, LONG) override { return E_NOTIMPL; }
  STDMETHODIMP GetFormattedText(TfEditCookie, IDataObject** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetEmbedded(TfEditCookie, REFGUID, REFIID, IUnknown** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP InsertEmbedded(TfEditCookie, DWORD, IDataObject*) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftStart(TfEditCookie, LONG, LONG* shifted, const TF_HALTCOND*) override {
    if (shifted) *shifted = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP ShiftEnd(TfEditCookie, LONG, LONG* shifted, const TF_HALTCOND*) override {
    if (shifted) *shifted = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP ShiftStartToRange(TfEditCookie, ITfRange*, TfAnchor) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftEndToRange(TfEditCookie, ITfRange*, TfAnchor) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftStartRegion(TfEditCookie, TfShiftDir, BOOL* no_region) override {
    if (no_region) *no_region = FALSE;
    return E_NOTIMPL;
  }
  STDMETHODIMP ShiftEndRegion(TfEditCookie, TfShiftDir, BOOL* no_region) override {
    if (no_region) *no_region = FALSE;
    return E_NOTIMPL;
  }
  STDMETHODIMP IsEmpty(TfEditCookie, BOOL* empty) override {
    if (empty) *empty = TRUE;
    return S_OK;
  }
  STDMETHODIMP Collapse(TfEditCookie, TfAnchor) override { return S_OK; }
  STDMETHODIMP IsEqualStart(TfEditCookie, ITfRange*, TfAnchor, BOOL* equal) override {
    if (equal) *equal = FALSE;
    return E_NOTIMPL;
  }
  STDMETHODIMP IsEqualEnd(TfEditCookie, ITfRange*, TfAnchor, BOOL* equal) override {
    if (equal) *equal = FALSE;
    return E_NOTIMPL;
  }
  STDMETHODIMP CompareStart(TfEditCookie, ITfRange*, TfAnchor, LONG* result) override {
    if (result) *result = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP CompareEnd(TfEditCookie, ITfRange*, TfAnchor, LONG* result) override {
    if (result) *result = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP AdjustForInsert(TfEditCookie, ULONG, BOOL* insert_ok) override {
    if (insert_ok) *insert_ok = TRUE;
    return S_OK;
  }
  STDMETHODIMP GetGravity(TfGravity* start, TfGravity* end) override {
    if (!start || !end) return E_POINTER;
    *start = *end = TF_GRAVITY_FORWARD;
    return S_OK;
  }
  STDMETHODIMP SetGravity(TfEditCookie, TfGravity, TfGravity) override { return S_OK; }
  STDMETHODIMP Clone(ITfRange** clone) override {
    if (!clone) return E_POINTER;
    *clone = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetContext(ITfContext** context) override {
    if (context) *context = nullptr;
    return E_NOTIMPL;
  }

 private:
  LONG refs_{1};
};

class FakeInputScope : public ITfInputScope {
 public:
  explicit FakeInputScope(std::vector<InputScope> values) : scopes(std::move(values)) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfInputScope) return E_NOINTERFACE;
    *out = static_cast<ITfInputScope*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }
  STDMETHODIMP GetInputScopes(InputScope** out, UINT* count) override {
    if (!out || !count) return E_POINTER;
    *out = nullptr;
    *count = 0;
    if (FAILED(get_result)) return get_result;
    if (null_array) {
      *count = static_cast<UINT>(scopes.size());
      return S_OK;
    }
    // The guard frees this with CoTaskMemFree, as TSF requires of a provider.
    const UINT size = static_cast<UINT>(scopes.size());
    if (size) {
      auto* buffer = static_cast<InputScope*>(CoTaskMemAlloc(sizeof(InputScope) * size));
      if (!buffer) return E_OUTOFMEMORY;
      std::copy(scopes.begin(), scopes.end(), buffer);
      *out = buffer;
    }
    *count = size;
    return S_OK;
  }
  STDMETHODIMP GetPhrase(BSTR**, UINT* count) override {
    if (count) *count = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetRegularExpression(BSTR*) override { return E_NOTIMPL; }
  STDMETHODIMP GetSRGS(BSTR*) override { return E_NOTIMPL; }
  STDMETHODIMP GetXML(BSTR*) override { return E_NOTIMPL; }

  std::vector<InputScope> scopes;
  HRESULT get_result{S_OK};
  // Breaks the contract: a count without an array (DEV-2770).
  bool null_array{false};

 private:
  LONG refs_{1};
};

class FakeInputScopeProperty final : public ITfReadOnlyProperty {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfReadOnlyProperty) return E_NOINTERFACE;
    *out = static_cast<ITfReadOnlyProperty*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }
  STDMETHODIMP GetType(GUID* type) override {
    if (type) *type = GUID_PROP_INPUTSCOPE;
    return S_OK;
  }
  STDMETHODIMP EnumRanges(TfEditCookie, IEnumTfRanges** out, ITfRange*) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetValue(TfEditCookie, ITfRange*, VARIANT* value) override {
    if (!value) return E_POINTER;
    VariantInit(value);
    if (empty_value || (FAILED(get_value_result) && !value_on_failure)) return get_value_result;
    if (!variant_is_unknown) {
      value->vt = VT_I4;
      value->lVal = 1;
      return get_value_result;
    }
    value->vt = VT_UNKNOWN;
    value->punkVal = scope;
    if (value->punkVal) value->punkVal->AddRef();
    return get_value_result;
  }
  STDMETHODIMP GetContext(ITfContext** context) override {
    if (context) *context = nullptr;
    return E_NOTIMPL;
  }

  IUnknown* scope{nullptr};
  bool variant_is_unknown{true};
  bool empty_value{false};
  bool value_on_failure{false};
  HRESULT get_value_result{S_OK};

 private:
  LONG refs_{1};
};

class FakeCompartment final : public ITfCompartment {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfCompartment) return E_NOINTERFACE;
    *out = static_cast<ITfCompartment*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }
  STDMETHODIMP SetValue(TfClientId, const VARIANT*) override { return E_NOTIMPL; }
  STDMETHODIMP GetValue(VARIANT* out) override {
    if (!out) return E_POINTER;
    VariantInit(out);
    // An unset compartment reads back as VT_EMPTY, as TSF reports it.
    if (value) {
      out->vt = VT_I4;
      out->lVal = value;
    }
    return S_OK;
  }

  LONG value{0};

 private:
  LONG refs_{1};
};

// Chromium writes the disabled flags through ITfCompartmentMgr on the context.
class FakeCompartmentMgr final : public ITfCompartmentMgr {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfCompartmentMgr) return E_NOINTERFACE;
    *out = static_cast<ITfCompartmentMgr*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }
  STDMETHODIMP GetCompartment(REFGUID id, ITfCompartment** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (FAILED(get_result)) return get_result;
    FakeCompartment* compartment = nullptr;
    if (id == GUID_COMPARTMENT_KEYBOARD_DISABLED) compartment = &keyboard_disabled;
    if (id == GUID_COMPARTMENT_EMPTYCONTEXT) compartment = &empty_context;
    if (!compartment) return E_INVALIDARG;
    compartment->AddRef();
    *out = compartment;
    return S_OK;
  }
  STDMETHODIMP ClearCompartment(TfClientId, REFGUID) override { return E_NOTIMPL; }
  STDMETHODIMP EnumCompartments(IEnumGUID** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }

  FakeCompartment keyboard_disabled;
  FakeCompartment empty_context;
  HRESULT get_result{S_OK};

 private:
  LONG refs_{1};
};

// Only the calls the guard makes carry behaviour; the rest of ITfContext is
// present because COM demands the whole vtable.
class FakeGuardContext : public ITfContext {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid == IID_ITfCompartmentMgr && provides_compartments) {
      *out = static_cast<ITfCompartmentMgr*>(&compartments);
      compartments.AddRef();
      return S_OK;
    }
    if (riid != IID_IUnknown && riid != IID_ITfContext) return E_NOINTERFACE;
    *out = static_cast<ITfContext*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }

  STDMETHODIMP RequestEditSession(TfClientId, ITfEditSession* session, DWORD flags,
                                  HRESULT* session_result) override {
    if (!session_result) return E_POINTER;
    last_flags = flags;
    ++request_count;
    if (FAILED(request_result)) {
      *session_result = E_FAIL;
      return request_result;
    }
    if (run_session && session) {
      *session_result = session->DoEditSession(1);
      return S_OK;
    }
    // TF_S_ASYNC stands for an app that defers the session past our answer.
    *session_result = deferred_result;
    return S_OK;
  }
  STDMETHODIMP InWriteSession(TfClientId, BOOL* write) override {
    if (write) *write = FALSE;
    return S_OK;
  }
  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION* selection,
                            ULONG* fetched) override {
    if (!selection || !fetched) return E_POINTER;
    *fetched = 0;
    if (FAILED(selection_result)) return selection_result;
    selection[0] = {};
    selection[0].range = &range;
    range.AddRef();
    *fetched = 1;
    return S_OK;
  }
  STDMETHODIMP SetSelection(TfEditCookie, ULONG, const TF_SELECTION*) override { return E_NOTIMPL; }
  STDMETHODIMP GetStart(TfEditCookie, ITfRange** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetEnd(TfEditCookie, ITfRange** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetActiveView(ITfContextView** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumViews(IEnumTfContextViews** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetStatus(TF_STATUS* status) override {
    if (status) *status = {};
    return S_OK;
  }
  STDMETHODIMP GetProperty(REFGUID, ITfProperty** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetAppProperty(REFGUID guid, ITfReadOnlyProperty** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (FAILED(app_property_result)) return app_property_result;
    if (!provides_input_scope || guid != GUID_PROP_INPUTSCOPE) return E_NOTIMPL;
    *out = &property;
    property.AddRef();
    return S_OK;
  }
  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumProperties(IEnumTfProperties** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup** out) override {
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }

  FakeRange range;
  FakeInputScopeProperty property;
  FakeCompartmentMgr compartments;
  bool provides_compartments{true};
  bool provides_input_scope{true};
  HRESULT app_property_result{S_OK};
  bool run_session{true};
  HRESULT request_result{S_OK};
  HRESULT deferred_result{TF_S_ASYNC};
  HRESULT selection_result{S_OK};
  int request_count{0};
  DWORD last_flags{0};

 private:
  LONG refs_{1};
};

template <typename Fake>
class RefCountedGuardFake final : public Fake {
 public:
  using Fake::Fake;

  STDMETHODIMP_(ULONG) Release() override {
    const ULONG remaining = Fake::Release();
    if (remaining == 0) delete this;
    return remaining;
  }
};

class TsfTipAiInputScopeGateTest : public testing::Test {
 protected:
  TsfTipAiInputScopeGateTest() {
    context.Attach(new RefCountedGuardFake<FakeGuardContext>());
    scope.Attach(new RefCountedGuardFake<FakeInputScope>(std::vector<InputScope>{IS_DEFAULT}));
    context->property.scope = scope.Get();
  }

  ScopedFocusClassificationForTest focus{InputScopeClass::Normal};
  ComPtr<RefCountedGuardFake<FakeInputScope>> scope;
  ComPtr<RefCountedGuardFake<FakeGuardContext>> context;
};

// Wires a scope provider into the context the way a cooperating app would.
InputScopeClass ClassifyWithScopes(FakeGuardContext& context, FakeInputScope& scope) {
  context.property.scope = &scope;
  return ClassifyInputScope(&context, 1);
}
}  // namespace

TEST(TsfTipAiInputGuardTest, PasswordAndPinScopesClassifyAsPassword) {
  for (const auto value : {IS_PASSWORD, IS_NUMERIC_PASSWORD, IS_NUMERIC_PIN, IS_ALPHANUMERIC_PIN,
                           IS_ALPHANUMERIC_PIN_SET}) {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT, value});
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Password) << value;
    const auto gate = CombineInputGate(InputScopeClass::Normal, InputScopeClass::Password);
    EXPECT_FALSE(gate.ai_allowed) << value;
    EXPECT_TRUE(gate.secure) << value;
  }
}

TEST(TsfTipAiInputGuardTest, OrdinaryScopeClassifiesAsNormalAndIsNotSecure) {
  FakeGuardContext context;
  FakeInputScope scope({IS_DEFAULT});
  EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Normal);
  EXPECT_EQ(context.last_flags, static_cast<DWORD>(TF_ES_SYNC | TF_ES_READ));
}

TEST(TsfTipAiInputGuardTest, EmptyScopeSetIsUnknownSoAiIsRefusedButLearningIsNot) {
  FakeGuardContext context;
  FakeInputScope scope({});
  // Fail closed for AI (spec section 2) without claiming a password was found:
  // treating "no scopes" as secure would silently stop learning everywhere.
  EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  const auto gate = CombineInputGate(InputScopeClass::Normal, InputScopeClass::Unknown);
  EXPECT_FALSE(gate.ai_allowed);
  EXPECT_FALSE(gate.secure);
}

// AI requires normal focus and either a normal scope or an absent scope property.
TEST(TsfTipAiInputGuardTest, AiRequiresNormalFocusAndNormalOrMissingScope) {
  const auto allowed = CombineInputGate(InputScopeClass::Normal, InputScopeClass::Normal);
  EXPECT_TRUE(allowed.ai_allowed);
  EXPECT_FALSE(allowed.secure);

  EXPECT_TRUE(CombineInputGate(InputScopeClass::Normal, InputScopeClass::Unknown,
                               InputScopeProbeStatus::NoProperty)
                  .ai_allowed);
  EXPECT_FALSE(CombineInputGate(InputScopeClass::Unknown, InputScopeClass::Unknown,
                                InputScopeProbeStatus::NoProperty)
                   .ai_allowed);
  EXPECT_FALSE(CombineInputGate(InputScopeClass::Password, InputScopeClass::Unknown,
                                InputScopeProbeStatus::NoProperty)
                   .ai_allowed);

  for (const auto focus : {InputScopeClass::Unknown, InputScopeClass::Password})
    for (const auto scope :
         {InputScopeClass::Unknown, InputScopeClass::Password, InputScopeClass::Normal})
      EXPECT_FALSE(CombineInputGate(focus, scope).ai_allowed);
  for (const auto scope : {InputScopeClass::Unknown, InputScopeClass::Password})
    EXPECT_FALSE(CombineInputGate(InputScopeClass::Normal, scope).ai_allowed);

  // A password-styled focus window is secure whatever the scope says.
  for (const auto scope :
       {InputScopeClass::Unknown, InputScopeClass::Password, InputScopeClass::Normal})
    EXPECT_TRUE(CombineInputGate(InputScopeClass::Password, scope).secure);
  // An unresolvable focus window alone never claims secure; the foreground-app
  // axis in TextService::ResolvePrivacy is what backstops that case.
  EXPECT_FALSE(CombineInputGate(InputScopeClass::Unknown, InputScopeClass::Normal).secure);
}

TEST(TsfTipAiInputGuardTest, MissingOrUnusableInputScopePropertyIsUnknown) {
  {
    FakeGuardContext context;
    context.provides_input_scope = false;
    EXPECT_EQ(ClassifyInputScope(&context, 1), InputScopeClass::Unknown);
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    context.property.get_value_result = E_FAIL;
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    context.property.variant_is_unknown = false;
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    scope.get_result = E_FAIL;
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    context.selection_result = E_FAIL;
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  }
}

TEST(TsfTipAiInputGuardTest, DeferredOrRefusedEditSessionIsUnknown) {
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    context.run_session = false;  // App answered but ran the session later.
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    context.request_result = TF_E_SYNCHRONOUS;
    EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Unknown);
  }
}

TEST(TsfTipAiInputGuardTest, NullContextIsUnknownAndRefusesAi) {
  EXPECT_EQ(ClassifyInputScope(nullptr, 1), InputScopeClass::Unknown);
  const auto gate = azookey::tsf::EvaluateInputGate(nullptr, 1);
  EXPECT_FALSE(gate.ai_allowed);
  EXPECT_FALSE(gate.secure);
}

TEST(TsfTipAiInputGuardTest, PasswordStyledEditWindowClassifiesAsPassword) {
  HWND window = CreateWindowExW(0, L"EDIT", L"", WS_POPUP | ES_PASSWORD, 0, 0, 10, 10, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
  ASSERT_NE(window, nullptr);
  EXPECT_EQ(ClassifyFocusWindow(window), InputScopeClass::Password);
  DestroyWindow(window);

  HWND plain = CreateWindowExW(0, L"EDIT", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
  ASSERT_NE(plain, nullptr);
  EXPECT_EQ(ClassifyFocusWindow(plain), InputScopeClass::Normal);
  DestroyWindow(plain);
}

TEST(TsfTipAiInputGuardTest, NoFocusWindowIsUnknown) {
  EXPECT_EQ(ClassifyFocusWindow(nullptr), InputScopeClass::Unknown);
}

// DEV-1483: Chromium's <input type="password"> context, as tsf_bridge.cc and
// tsf_input_scope.cc build it. The scope is IS_PRIVATE (never IS_PASSWORD) and
// the context carries KEYBOARD_DISABLED and EMPTYCONTEXT. Before the fix the
// scope classified as Normal and text typed there was learned.
TEST(TsfTipAiInputGuardTest, ChromiumPasswordContextIsDisabledAndSecure) {
  FakeGuardContext context;
  FakeInputScope scope({IS_PRIVATE});
  context.property.scope = &scope;
  context.compartments.keyboard_disabled.value = 1;
  context.compartments.empty_context.value = 1;

  EXPECT_TRUE(azookey::tsf::IsContextKeyboardDisabled(&context));
  const auto gate = azookey::tsf::EvaluateInputGate(&context, 1);
  EXPECT_TRUE(gate.secure);
  EXPECT_FALSE(gate.ai_allowed);
  EXPECT_TRUE(gate.keyboard_disabled);
  EXPECT_FALSE(gate.learning_allowed);
  EXPECT_EQ(gate.scope.status, azookey::tsf::InputScopeProbeStatus::Skipped);
  // The disabled flag is answer enough; no edit session is requested.
  EXPECT_EQ(context.request_count, 0);
}

TEST(TsfTipAiInputGuardTest, EitherDisabledCompartmentAloneDisablesTheContext) {
  {
    FakeGuardContext context;
    context.compartments.keyboard_disabled.value = 1;
    EXPECT_TRUE(azookey::tsf::IsContextKeyboardDisabled(&context));
  }
  {
    // Windows 11 Chromium also marks its no-field context EMPTYCONTEXT only.
    FakeGuardContext context;
    context.compartments.empty_context.value = 1;
    EXPECT_TRUE(azookey::tsf::IsContextKeyboardDisabled(&context));
  }
}

TEST(TsfTipAiInputGuardTest, UnreadableOrClearCompartmentsAreNotDisabled) {
  EXPECT_FALSE(azookey::tsf::IsContextKeyboardDisabled(nullptr));
  {
    FakeGuardContext context;
    EXPECT_FALSE(azookey::tsf::IsContextKeyboardDisabled(&context));
  }
  {
    // Most apps never touch these compartments; failing closed here would
    // stop the IME everywhere.
    FakeGuardContext context;
    context.provides_compartments = false;
    EXPECT_FALSE(azookey::tsf::IsContextKeyboardDisabled(&context));
  }
  {
    FakeGuardContext context;
    context.compartments.get_result = E_FAIL;
    EXPECT_FALSE(azookey::tsf::IsContextKeyboardDisabled(&context));
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT});
    context.property.scope = &scope;
    const auto gate = azookey::tsf::EvaluateInputGate(&context, 1);
    EXPECT_FALSE(gate.keyboard_disabled);
    EXPECT_FALSE(gate.secure);
    EXPECT_TRUE(gate.learning_allowed);
    EXPECT_EQ(context.request_count, 1);
  }
}

// IS_PRIVATE alone is also what Chromium sends for incognito fields, so it
// withholds learning and AI but is not a password (spec section 3 `private`).
TEST(TsfTipAiInputGuardTest, PrivateScopeWithholdsLearningButIsNotSecure) {
  FakeGuardContext context;
  FakeInputScope scope({IS_PRIVATE});
  EXPECT_EQ(ClassifyWithScopes(context, scope), InputScopeClass::Private);
  const auto gate = CombineInputGate(InputScopeClass::Normal, InputScopeClass::Private);
  EXPECT_FALSE(gate.learning_allowed);
  EXPECT_FALSE(gate.ai_allowed);
  EXPECT_FALSE(gate.secure);

  FakeGuardContext both_context;
  FakeInputScope both({IS_PRIVATE, IS_PASSWORD});
  EXPECT_EQ(ClassifyWithScopes(both_context, both), InputScopeClass::Password);
  const auto mixed = azookey::tsf::ProbeInputScope(&both_context, 1);
  EXPECT_TRUE(mixed.private_scope);
  EXPECT_EQ(mixed.classification, InputScopeClass::Password);

  EXPECT_TRUE(CombineInputGate(InputScopeClass::Normal, InputScopeClass::Normal).learning_allowed);
  EXPECT_TRUE(CombineInputGate(InputScopeClass::Normal, InputScopeClass::Unknown).learning_allowed);
}

TEST(TsfTipAiInputGuardTest, ProbeReportsScopeValuesAndWhereItStopped) {
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_DEFAULT, IS_PRIVATE});
    context.property.scope = &scope;
    const auto probe = azookey::tsf::ProbeInputScope(&context, 1);
    EXPECT_EQ(probe.status, azookey::tsf::InputScopeProbeStatus::Read);
    EXPECT_EQ(probe.scopes, "0,61");
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({});
    context.property.scope = &scope;
    EXPECT_EQ(azookey::tsf::ProbeInputScope(&context, 1).status,
              azookey::tsf::InputScopeProbeStatus::Empty);
  }
  {
    FakeGuardContext context;
    context.provides_input_scope = false;
    EXPECT_EQ(azookey::tsf::ProbeInputScope(&context, 1).status,
              azookey::tsf::InputScopeProbeStatus::NoProperty);
  }
  {
    FakeGuardContext context;
    context.run_session = false;
    EXPECT_EQ(azookey::tsf::ProbeInputScope(&context, 1).status,
              azookey::tsf::InputScopeProbeStatus::SessionFailed);
  }
  EXPECT_EQ(azookey::tsf::ProbeInputScope(nullptr, 1).status,
            azookey::tsf::InputScopeProbeStatus::NoContext);
}

TEST_F(TsfTipAiInputScopeGateTest, MissingPropertyAllowsAiButKeepsBodyLoggingBlocked) {
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal","redactLogs":false}})");
  ASSERT_TRUE(service.resolve_detailed_logging_for_test(context.Get()));

  context->provides_input_scope = false;
  const auto gate = EvaluateInputGate(context.Get(), 1);
  EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::NoProperty);
  EXPECT_EQ(InputScopeProbeStatusName(gate.scope.status), "no_property");
  EXPECT_EQ(gate.scope.classification, InputScopeClass::Unknown);
  EXPECT_TRUE(gate.ai_allowed);
  EXPECT_TRUE(service.resolve_ai_privacy_for_test(context.Get()).ai);
  EXPECT_FALSE(service.resolve_detailed_logging_for_test(context.Get()));
}

TEST_F(TsfTipAiInputScopeGateTest, EmptyPropertyValueCountsAsMissing) {
  context->property.empty_value = true;
  for (const auto result : {S_OK, S_FALSE}) {
    SCOPED_TRACE(result);
    context->property.get_value_result = result;
    const auto gate = EvaluateInputGate(context.Get(), 1);
    EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::NoProperty);
    EXPECT_EQ(InputScopeProbeStatusName(gate.scope.status), "no_property");
    EXPECT_EQ(gate.scope.classification, InputScopeClass::Unknown);
    EXPECT_TRUE(gate.ai_allowed);
  }
}

// DEV-2735: what WinUI 3 text boxes and Notepad answer when no scope is named.
TEST_F(TsfTipAiInputScopeGateTest, EFailWithEmptyValueCountsAsMissing) {
  context->property.get_value_result = E_FAIL;
  const auto gate = EvaluateInputGate(context.Get(), 1);
  EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::NoProperty);
  EXPECT_EQ(gate.scope.classification, InputScopeClass::Unknown);
  EXPECT_TRUE(gate.ai_allowed);
  EXPECT_FALSE(gate.secure);
}

TEST_F(TsfTipAiInputScopeGateTest, EFailWithValueBlocksAi) {
  context->property.get_value_result = E_FAIL;
  context->property.value_on_failure = true;
  for (const bool readable_type : {true, false}) {
    SCOPED_TRACE(readable_type);
    context->property.variant_is_unknown = readable_type;
    const auto gate = EvaluateInputGate(context.Get(), 1);
    EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::ReadFailed);
    EXPECT_FALSE(gate.ai_allowed);
  }
}

TEST_F(TsfTipAiInputScopeGateTest, OtherGetValueFailuresBlockAi) {
  for (const auto result : {E_UNEXPECTED, E_NOTIMPL, E_INVALIDARG, TF_E_NOLOCK, TF_E_DISCONNECTED,
                            HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)}) {
    SCOPED_TRACE(result);
    context->property.get_value_result = result;
    const auto gate = EvaluateInputGate(context.Get(), 1);
    EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::ReadFailed);
    EXPECT_FALSE(gate.ai_allowed);
  }
}

// An ai-cleanup batch is learned only when both the AI and the learning axis
// allow it, so these pairs fix which fields the E_FAIL rule opens.
TEST_F(TsfTipAiInputScopeGateTest, AiAndLearningAxesPerScopeAnswer) {
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal"}})");
  const auto expect_axes = [&](bool ai, bool learning) {
    EXPECT_EQ(service.resolve_ai_privacy_for_test(context.Get()).ai, ai);
    EXPECT_EQ(service.resolve_learning_allowed_for_test(context.Get()), learning);
  };

  context->property.get_value_result = E_FAIL;
  expect_axes(true, true);
  context->property.get_value_result = E_UNEXPECTED;
  expect_axes(false, true);
  context->property.get_value_result = S_OK;

  for (const auto value : {IS_PASSWORD, IS_NUMERIC_PASSWORD, IS_NUMERIC_PIN, IS_ALPHANUMERIC_PIN,
                           IS_ALPHANUMERIC_PIN_SET, IS_PRIVATE}) {
    SCOPED_TRACE(value);
    scope->scopes = {value};
    expect_axes(false, false);
  }
  // A password-styled window decides before the scope answer is read.
  const ScopedFocusClassificationForTest password_focus{InputScopeClass::Password};
  context->property.get_value_result = E_FAIL;
  expect_axes(false, false);
}

TEST_F(TsfTipAiInputScopeGateTest, ProbeKeepsTheGetValueResult) {
  EXPECT_EQ(EvaluateInputGate(context.Get(), 1).scope.value_result, S_OK);
  for (const auto result : {E_FAIL, E_UNEXPECTED}) {
    context->property.get_value_result = result;
    EXPECT_EQ(EvaluateInputGate(context.Get(), 1).scope.value_result, result);
  }
  context->provides_input_scope = false;
  EXPECT_FALSE(EvaluateInputGate(context.Get(), 1).scope.value_result);
}

TEST_F(TsfTipAiInputScopeGateTest, ScopeReadFailuresBlockAi) {
  const auto expect_read_failure = [this] {
    const auto gate = EvaluateInputGate(context.Get(), 1);
    EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::ReadFailed);
    EXPECT_EQ(InputScopeProbeStatusName(gate.scope.status), "read_failed");
    EXPECT_FALSE(gate.ai_allowed);
  };

  context->app_property_result = E_FAIL;
  expect_read_failure();
  context->app_property_result = S_OK;

  context->property.variant_is_unknown = false;
  expect_read_failure();
  context->property.variant_is_unknown = true;

  context->property.scope = &context->range;
  expect_read_failure();
  context->property.scope = scope.Get();

  scope->get_result = E_FAIL;
  expect_read_failure();
  scope->get_result = S_OK;

  scope->null_array = true;
  expect_read_failure();
}

TEST_F(TsfTipAiInputScopeGateTest, RefusedSessionAndEmptyScopesBlockAi) {
  context->request_result = TF_E_SYNCHRONOUS;
  const auto refused = EvaluateInputGate(context.Get(), 1);
  EXPECT_EQ(refused.scope.status, InputScopeProbeStatus::SessionFailed);
  EXPECT_FALSE(refused.ai_allowed);
  context->request_result = S_OK;

  scope->scopes.clear();
  const auto empty = EvaluateInputGate(context.Get(), 1);
  EXPECT_EQ(empty.scope.status, InputScopeProbeStatus::Empty);
  EXPECT_FALSE(empty.ai_allowed);
}

TEST_F(TsfTipAiInputScopeGateTest, PasswordFocusBlocksAiEvenWithoutProperty) {
  const ScopedFocusClassificationForTest password_focus{InputScopeClass::Password};
  context->provides_input_scope = false;
  const auto gate = EvaluateInputGate(context.Get(), 1, std::nullopt, true);
  EXPECT_EQ(gate.scope.status, InputScopeProbeStatus::NoProperty);
  EXPECT_TRUE(gate.secure);
  EXPECT_FALSE(gate.ai_allowed);
}

// M67 (app-profile-spec §13.2, §13.3): the field kind comes from the same
// probe as the M46 classification and never changes that classification.
TEST(TsfTipInputScopeFieldTest, EachTableValueNamesItsGroup) {
  using azookey::tsf::InputScopeField;
  const std::vector<std::pair<InputScope, InputScopeField>> table{
      {IS_URL, InputScopeField::Url},
      {IS_EMAIL_USERNAME, InputScopeField::Email},
      {IS_EMAIL_SMTPEMAILADDRESS, InputScopeField::Email},
      {IS_EMAILNAME_OR_ADDRESS, InputScopeField::Email},
      {IS_DIGITS, InputScopeField::Number},
      {IS_NUMBER, InputScopeField::Number},
      {IS_TELEPHONE_FULLTELEPHONENUMBER, InputScopeField::Number},
      {IS_TELEPHONE_COUNTRYCODE, InputScopeField::Number},
      {IS_TELEPHONE_AREACODE, InputScopeField::Number},
      {IS_TELEPHONE_LOCALNUMBER, InputScopeField::Number},
      {IS_ALPHANUMERIC_HALFWIDTH, InputScopeField::AlphanumericHalfWidth},
      {IS_SEARCH, InputScopeField::Search},
      {IS_SEARCH_INCREMENTAL, InputScopeField::Search}};
  for (const auto& [value, field] : table) {
    FakeGuardContext context;
    FakeInputScope scope({value});
    context.property.scope = &scope;
    const auto probe = azookey::tsf::ProbeInputScope(&context, 1);
    EXPECT_EQ(probe.field, field) << value;
    EXPECT_EQ(probe.classification, InputScopeClass::Normal) << value;
    EXPECT_EQ(azookey::tsf::StartsInAlphanumericMode(field), field != InputScopeField::Search)
        << value;
    EXPECT_TRUE(azookey::tsf::SuppressesAutoPunctuation(field)) << value;
  }
}

TEST(TsfTipInputScopeFieldTest, FirstListedValueDecidesAndOthersNameNoKind) {
  using azookey::tsf::InputScopeField;
  const auto field_of = [](std::vector<InputScope> values) {
    FakeGuardContext context;
    FakeInputScope scope(std::move(values));
    context.property.scope = &scope;
    return azookey::tsf::ProbeInputScope(&context, 1).field;
  };
  EXPECT_EQ(field_of({IS_DEFAULT, IS_SEARCH, IS_URL}), InputScopeField::Search);
  EXPECT_EQ(field_of({IS_URL, IS_SEARCH}), InputScopeField::Url);
  for (const auto value : {IS_DEFAULT, IS_FILE_FULLFILEPATH, IS_LOGINNAME, IS_PERSONALNAME_FULLNAME,
                           IS_DATE_FULLDATE, IS_TIME_FULLTIME, IS_FORMULA, IS_YOMI, IS_HIRAGANA,
                           IS_KATAKANA_HALFWIDTH, IS_KATAKANA_FULLWIDTH, IS_ALPHANUMERIC_FULLWIDTH,
                           IS_NUMBER_FULLWIDTH, IS_PASSWORD, IS_NUMERIC_PASSWORD, IS_NUMERIC_PIN,
                           IS_ALPHANUMERIC_PIN, IS_ALPHANUMERIC_PIN_SET, IS_PRIVATE})
    EXPECT_EQ(field_of({value}), InputScopeField::None) << value;
  EXPECT_EQ(field_of({}), InputScopeField::None);
  // IS_PRIVATE alongside a listed value keeps both: the kind and the learning ban.
  FakeGuardContext context;
  FakeInputScope scope({IS_URL, IS_PRIVATE});
  context.property.scope = &scope;
  const auto probe = azookey::tsf::ProbeInputScope(&context, 1);
  EXPECT_EQ(probe.field, InputScopeField::Url);
  EXPECT_TRUE(probe.private_scope);
  EXPECT_EQ(probe.classification, InputScopeClass::Private);
  // A password value alongside a listed value stays a password field.
  EXPECT_EQ(field_of({IS_PASSWORD, IS_URL}), InputScopeField::Url);
  FakeGuardContext password_context;
  FakeInputScope password({IS_PASSWORD, IS_URL});
  EXPECT_EQ(ClassifyWithScopes(password_context, password), InputScopeClass::Password);
}

TEST(TsfTipInputScopeFieldTest, UnreadScopesNameNoKind) {
  using azookey::tsf::InputScopeField;
  {
    FakeGuardContext context;
    context.provides_input_scope = false;
    EXPECT_EQ(azookey::tsf::ProbeInputScope(&context, 1).field, InputScopeField::None);
  }
  {
    FakeGuardContext context;
    FakeInputScope scope({IS_URL});
    context.property.scope = &scope;
    context.run_session = false;
    const auto probe = azookey::tsf::ProbeInputScope(&context, 1);
    EXPECT_EQ(probe.status, azookey::tsf::InputScopeProbeStatus::SessionFailed);
    EXPECT_EQ(probe.field, InputScopeField::None);
  }
  EXPECT_EQ(azookey::tsf::InputScopeFieldName(InputScopeField::Url), "url");
  EXPECT_EQ(azookey::tsf::InputScopeFieldName(InputScopeField::None), "none");
}

// The bundled list ships with the app and is only ever changed by a reviewed
// repository change (spec section 4.1.1), so it is pinned here verbatim.
TEST(TsfTipSecureAppsTest, BundledDefaultsMatchTheSpecList) {
  const std::vector<std::string_view> expected{
      "keepass.exe",  "keepassxc.exe",          "1password.exe", "bitwarden.exe",
      "lastpass.exe", "credentialuibroker.exe", "lsass.exe"};
  const std::vector<std::string_view> actual(azookey::core::kDefaultSecureApps.begin(),
                                             azookey::core::kDefaultSecureApps.end());
  EXPECT_EQ(actual, expected);
}

TEST(TsfTipSecureAppsTest, EffectiveListIsDefaultsUnionUserAdditionsAndIgnoresCase) {
  const std::vector<std::string> user{"mysecret.exe"};
  EXPECT_TRUE(azookey::core::IsSecureApp("keepass.exe", {}));
  EXPECT_TRUE(azookey::core::IsSecureApp("KeePass.exe", {}));
  EXPECT_TRUE(azookey::core::IsSecureApp("MySecret.EXE", user));
  EXPECT_FALSE(azookey::core::IsSecureApp("notepad.exe", user));
  EXPECT_FALSE(azookey::core::IsSecureApp("", user));
  // A user list cannot subtract a bundled default (spec section 4.1).
  EXPECT_TRUE(azookey::core::IsSecureApp("lsass.exe", user));
}

TEST(TsfTipSecureAppsTest, InvalidSecureAppsDegradeToDefaultsOnly) {
  const auto parse = [](const char* json) {
    const auto value = azookey::ipc::json::Parse(json);
    return value ? azookey::core::ParseSecureApps(*value) : std::vector<std::string>{};
  };
  EXPECT_TRUE(parse(R"({"privacy":{"secureApps":"keepass.exe"}})").empty());
  EXPECT_TRUE(parse(R"({"privacy":{"secureApps":[1,true,""]}})").empty());
  EXPECT_TRUE(parse(R"({"privacy":{}})").empty());
  EXPECT_TRUE(parse(R"({})").empty());
  EXPECT_EQ(parse(R"({"privacy":{"secureApps":["MyApp.EXE",5]}})"),
            std::vector<std::string>{"myapp.exe"});
}
