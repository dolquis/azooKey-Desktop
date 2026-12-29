#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <ctfutb.h>
#include <gtest/gtest.h>
#include <msctf.h>
#include <wrl/client.h>

#include <string_view>

#include "KeyboardStateGuard.h"
#include "azookey/tsf/TextService.h"
#include "azookey/tsf/TextServiceFactory.h"

// Verifies that TextService::ActivateEx derives its UI-less state from
// ITfThreadMgrEx::GetActiveFlags rather than the dwFlags argument (spec §2.10).

namespace {

class MockKeyboardCompartment final : public ITfCompartment, public ITfSource {
 public:
  explicit MockKeyboardCompartment(bool open) : open_(open) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfCompartment)
      *ppv = static_cast<ITfCompartment*>(this);
    else if (riid == IID_ITfSource)
      *ppv = static_cast<ITfSource*>(this);
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }
  STDMETHODIMP SetValue(TfClientId tid, const VARIANT* value) override {
    if (!value || value->vt != VT_I4) return E_INVALIDARG;
    ++set_count_;
    if (FAILED(set_result_)) return set_result_;
    unset_ = false;
    last_writer_ = tid;
    SetOpen(value->lVal != 0);
    return S_OK;
  }
  STDMETHODIMP GetValue(VARIANT* value) override {
    if (!value) return E_INVALIDARG;
    VariantInit(value);
    if (unset_) return S_FALSE;  // TSF reports an unset compartment this way.
    value->vt = VT_I4;
    value->lVal = open_ ? 1 : 0;
    return S_OK;
  }
  STDMETHODIMP AdviseSink(REFIID riid, IUnknown* sink, DWORD* cookie) override {
    if (!sink || !cookie) return E_POINTER;
    if (riid != IID_ITfCompartmentEventSink) return E_NOINTERFACE;
    if (sink_) return E_UNEXPECTED;
    const HRESULT hr =
        sink->QueryInterface(IID_ITfCompartmentEventSink, reinterpret_cast<void**>(&sink_));
    if (FAILED(hr)) return hr;
    *cookie = kCookie;
    ++advise_count_;
    return S_OK;
  }
  STDMETHODIMP UnadviseSink(DWORD cookie) override {
    if (cookie != kCookie || !sink_) return E_INVALIDARG;
    sink_->Release();
    sink_ = nullptr;
    ++unadvise_count_;
    return S_OK;
  }
  void SetOpen(bool open) {
    open_ = open;
    if (sink_) sink_->OnChange(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE);
  }
  int advise_count() const { return advise_count_; }
  int unadvise_count() const { return unadvise_count_; }
  TfClientId last_writer() const { return last_writer_; }
  int set_count() const { return set_count_; }
  // Simulates a compartment that no one has written yet (GetValue -> VT_EMPTY).
  void set_unset(bool unset) { unset_ = unset; }
  void set_set_result(HRESULT hr) { set_result_ = hr; }

 private:
  static constexpr DWORD kCookie = 0x516;
  LONG ref_count_{1};
  bool open_;
  ITfCompartmentEventSink* sink_{nullptr};
  int advise_count_{0};
  int unadvise_count_{0};
  TfClientId last_writer_{TF_CLIENTID_NULL};
  int set_count_{0};
  bool unset_{false};
  HRESULT set_result_{S_OK};
};

// Stands in for the language bar's sink on an item: counts OnUpdate calls.
class MockLangBarItemSink final : public ITfLangBarItemSink {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfLangBarItemSink) return E_NOINTERFACE;
    *ppv = static_cast<ITfLangBarItemSink*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }
  STDMETHODIMP OnUpdate(DWORD flags) override {
    ++updates;
    last_flags = flags;
    return S_OK;
  }
  int updates{0};
  DWORD last_flags{0};

 private:
  LONG ref_count_{1};
};

// Records AddItem / RemoveItem and, like the language bar, advises a sink on
// the added item. It keeps its own reference to the item until the test drops it.
class MockLangBarItemMgr final : public ITfLangBarItemMgr {
 public:
  ~MockLangBarItemMgr() { DropItem(); }
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfLangBarItemMgr) return E_NOINTERFACE;
    *ppv = static_cast<ITfLangBarItemMgr*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }
  STDMETHODIMP EnumItems(IEnumTfLangBarItems** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetItem(REFGUID, ITfLangBarItem** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP AddItem(ITfLangBarItem* item) override {
    if (!item) return E_INVALIDARG;
    ++add_count;
    if (FAILED(add_result)) return add_result;
    DropItem();
    item_ = item;
    item_->AddRef();
    ITfSource* source = nullptr;
    if (SUCCEEDED(item->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source)))) {
      if (SUCCEEDED(source->AdviseSink(IID_ITfLangBarItemSink, &sink, &sink_cookie_)))
        sink_advised_ = true;
      source->Release();
    }
    return S_OK;
  }
  STDMETHODIMP RemoveItem(ITfLangBarItem* item) override {
    ++remove_count;
    if (item != item_) return E_INVALIDARG;
    Unadvise();
    return S_OK;
  }
  STDMETHODIMP AdviseItemSink(ITfLangBarItemSink*, DWORD*, REFGUID) override { return E_NOTIMPL; }
  STDMETHODIMP UnadviseItemSink(DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP GetItemFloatingRect(DWORD, REFGUID, RECT*) override { return E_NOTIMPL; }
  STDMETHODIMP GetItemsStatus(ULONG, const GUID*, DWORD*) override { return E_NOTIMPL; }
  STDMETHODIMP GetItemNum(ULONG*) override { return E_NOTIMPL; }
  STDMETHODIMP GetItems(ULONG, ITfLangBarItem**, TF_LANGBARITEMINFO*, DWORD*, ULONG*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP AdviseItemsSink(ULONG, ITfLangBarItemSink**, const GUID*, DWORD*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP UnadviseItemsSink(ULONG, DWORD*) override { return E_NOTIMPL; }

  ITfLangBarItemButton* button() const {
    ITfLangBarItemButton* button = nullptr;
    if (item_) item_->QueryInterface(IID_ITfLangBarItemButton, reinterpret_cast<void**>(&button));
    if (button) button->Release();  // item_ keeps it alive.
    return button;
  }
  // Drops the mock's reference; returns what is left, 0 once no one holds the item.
  ULONG DropItem() {
    if (!item_) return 0;
    Unadvise();
    const ULONG left = item_->Release();
    item_ = nullptr;
    return left;
  }

  MockLangBarItemSink sink;
  int add_count{0};
  int remove_count{0};
  HRESULT add_result{S_OK};

 private:
  void Unadvise() {
    if (!sink_advised_ || !item_) return;
    ITfSource* source = nullptr;
    if (SUCCEEDED(item_->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source)))) {
      source->UnadviseSink(sink_cookie_);
      source->Release();
    }
    sink_advised_ = false;
  }
  LONG ref_count_{1};
  ITfLangBarItem* item_{nullptr};
  DWORD sink_cookie_{0};
  bool sink_advised_{false};
};

// Minimal thread manager mock implementing the interfaces ActivateEx touches:
// ITfThreadMgrEx (for GetActiveFlags), ITfKeystrokeMgr and ITfSource (so the
// sink advise succeeds and ActivateEx returns S_OK). GetActiveFlags returns a
// caller-configured value so each test can simulate UI-less / non-UI-less.
class MockThreadMgrEx : public ITfThreadMgrEx,
                        public ITfKeystrokeMgr,
                        public ITfCompartmentMgr,
                        public ITfSource {
 public:
  explicit MockThreadMgrEx(DWORD active_flags, bool keyboard_open = true)
      : active_flags_(active_flags), keyboard_compartment(keyboard_open) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfThreadMgr || riid == IID_ITfThreadMgrEx) {
      *ppv = static_cast<ITfThreadMgrEx*>(this);
    } else if (riid == IID_ITfKeystrokeMgr) {
      *ppv = static_cast<ITfKeystrokeMgr*>(this);
    } else if (riid == IID_ITfSource) {
      *ppv = static_cast<ITfSource*>(this);
    } else if (riid == IID_ITfCompartmentMgr) {
      *ppv = static_cast<ITfCompartmentMgr*>(this);
    } else if (riid == IID_ITfLangBarItemMgr && langbar) {
      return langbar->QueryInterface(riid, ppv);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }

  // ITfThreadMgr
  STDMETHODIMP Activate(TfClientId* ptid) override {
    if (ptid) *ptid = client_id;
    return S_OK;
  }
  STDMETHODIMP Deactivate() override { return S_OK; }
  STDMETHODIMP CreateDocumentMgr(ITfDocumentMgr** pp) override { if (pp) *pp = nullptr; return E_NOTIMPL; }
  STDMETHODIMP EnumDocumentMgrs(IEnumTfDocumentMgrs** pp) override { if (pp) *pp = nullptr; return E_NOTIMPL; }
  STDMETHODIMP GetFocus(ITfDocumentMgr** pp) override {
    if (!pp) return E_INVALIDARG;
    *pp = focus;
    if (!focus) return E_NOTIMPL;
    focus->AddRef();
    return S_OK;
  }
  STDMETHODIMP SetFocus(ITfDocumentMgr*) override { return E_NOTIMPL; }
  STDMETHODIMP AssociateFocus(HWND, ITfDocumentMgr*, ITfDocumentMgr** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP IsThreadFocus(BOOL* pf) override { if (pf) *pf = FALSE; return S_OK; }
  STDMETHODIMP GetFunctionProvider(REFCLSID, ITfFunctionProvider** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumFunctionProviders(IEnumTfFunctionProviders** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetGlobalCompartment(ITfCompartmentMgr** pp) override { if (pp) *pp = nullptr; return E_NOTIMPL; }

  // ITfCompartmentMgr
  STDMETHODIMP GetCompartment(REFGUID guid, ITfCompartment** pp) override {
    if (!pp) return E_INVALIDARG;
    *pp = nullptr;
    if (guid != GUID_COMPARTMENT_KEYBOARD_OPENCLOSE) return E_INVALIDARG;
    *pp = &keyboard_compartment;
    keyboard_compartment.AddRef();
    return S_OK;
  }
  STDMETHODIMP ClearCompartment(TfClientId, REFGUID) override { return E_NOTIMPL; }
  STDMETHODIMP EnumCompartments(IEnumGUID** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }

  // ITfThreadMgrEx
  STDMETHODIMP ActivateEx(TfClientId* ptid, DWORD) override {
    if (ptid) *ptid = client_id;
    return S_OK;
  }
  STDMETHODIMP GetActiveFlags(DWORD* pdwFlags) override {
    if (!pdwFlags) return E_POINTER;
    *pdwFlags = active_flags_;
    return S_OK;
  }

  // ITfKeystrokeMgr — only advise/unadvise need to succeed.
  STDMETHODIMP AdviseKeyEventSink(TfClientId, ITfKeyEventSink* sink, BOOL) override {
    if (!sink) return E_POINTER;
    key_sink_ = sink;
    key_sink_->AddRef();
    return S_OK;
  }
  STDMETHODIMP UnadviseKeyEventSink(TfClientId) override {
    if (key_sink_) { key_sink_->Release(); key_sink_ = nullptr; }
    return S_OK;
  }
  STDMETHODIMP GetForeground(CLSID* p) override { if (p) *p = GUID_NULL; return S_OK; }
  STDMETHODIMP TestKeyDown(WPARAM, LPARAM, BOOL* p) override { if (p) *p = FALSE; return E_NOTIMPL; }
  STDMETHODIMP TestKeyUp(WPARAM, LPARAM, BOOL* p) override { if (p) *p = FALSE; return E_NOTIMPL; }
  STDMETHODIMP KeyDown(WPARAM, LPARAM, BOOL* p) override { if (p) *p = FALSE; return E_NOTIMPL; }
  STDMETHODIMP KeyUp(WPARAM, LPARAM, BOOL* p) override { if (p) *p = FALSE; return E_NOTIMPL; }
  STDMETHODIMP GetPreservedKey(ITfContext*, const TF_PRESERVEDKEY*, GUID* p) override {
    if (p) *p = GUID_NULL;
    return E_NOTIMPL;
  }
  STDMETHODIMP IsPreservedKey(REFGUID, const TF_PRESERVEDKEY*, BOOL* p) override {
    if (p) *p = FALSE;
    return E_NOTIMPL;
  }
  STDMETHODIMP PreserveKey(TfClientId, REFGUID guid, const TF_PRESERVEDKEY* key, const WCHAR*,
                           ULONG) override {
    ++preserve_calls;
    preserved_guid = guid;
    if (key) preserved_key = *key;
    return preserve_result;
  }
  STDMETHODIMP UnpreserveKey(REFGUID guid, const TF_PRESERVEDKEY*) override {
    ++unpreserve_calls;
    unpreserved_guid = guid;
    return preserve_result;
  }
  STDMETHODIMP SetPreservedKeyDescription(REFGUID, const WCHAR*, ULONG) override { return E_NOTIMPL; }
  STDMETHODIMP GetPreservedKeyDescription(REFGUID, BSTR* p) override { if (p) *p = nullptr; return E_NOTIMPL; }
  STDMETHODIMP SimulatePreservedKey(ITfContext*, REFGUID, BOOL* p) override {
    if (p) *p = FALSE;
    return E_NOTIMPL;
  }

  // ITfSource — only the thread-manager-event-sink advise needs to succeed.
  // The thread focus sink is taken only when accept_thread_focus_sink is set.
  STDMETHODIMP AdviseSink(REFIID riid, IUnknown* punk, DWORD* cookie) override {
    if (!punk || !cookie) return E_POINTER;
    if (riid == IID_ITfThreadFocusSink && accept_thread_focus_sink) {
      // msctf calls the sink through the interface it asked for.
      ITfThreadFocusSink* sink = nullptr;
      if (FAILED(punk->QueryInterface(IID_ITfThreadFocusSink, reinterpret_cast<void**>(&sink))) ||
          !sink)
        return E_NOINTERFACE;
      ++focus_sink_advise_count;
      focus_sink_ = sink;
      *cookie = kFocusSinkCookie;
      return S_OK;
    }
    if (riid != IID_ITfThreadMgrEventSink) return E_NOINTERFACE;
    thread_sink_ = punk;
    thread_sink_->AddRef();
    *cookie = kSinkCookie;
    return S_OK;
  }
  STDMETHODIMP UnadviseSink(DWORD cookie) override {
    if (cookie == kFocusSinkCookie) {
      if (focus_sink_) {
        focus_sink_->Release();
        focus_sink_ = nullptr;
      }
      return S_OK;
    }
    if (thread_sink_) { thread_sink_->Release(); thread_sink_ = nullptr; }
    return cookie == kSinkCookie ? S_OK : E_INVALIDARG;
  }

  bool accept_thread_focus_sink{false};
  int focus_sink_advise_count{0};
  bool has_focus_sink() const { return focus_sink_ != nullptr; }
  // What msctf does when the thread loses or regains the UI focus.
  bool KillThreadFocus() { return focus_sink_ && SUCCEEDED(focus_sink_->OnKillThreadFocus()); }
  bool SetThreadFocus() { return focus_sink_ && SUCCEEDED(focus_sink_->OnSetThreadFocus()); }

  TfClientId client_id{7};
  // The document that has focus when the TIP is activated; null: none.
  ITfDocumentMgr* focus{nullptr};
  MockKeyboardCompartment keyboard_compartment;
  // Set to expose ITfLangBarItemMgr; null keeps the host without a language bar.
  MockLangBarItemMgr* langbar{nullptr};
  // Preserved keys (F10 debug window). E_NOTIMPL by default, as before.
  HRESULT preserve_result{E_NOTIMPL};
  int preserve_calls{0};
  int unpreserve_calls{0};
  GUID preserved_guid{};
  GUID unpreserved_guid{};
  TF_PRESERVEDKEY preserved_key{};

  // What msctf does when the focus document changes: it tells the advised
  // thread-manager sink at once. Returns whether a sink was there to tell.
  bool NotifyFocus(ITfDocumentMgr* focus) {
    if (!thread_sink_) return false;
    ITfThreadMgrEventSink* sink = nullptr;
    if (FAILED(thread_sink_->QueryInterface(IID_ITfThreadMgrEventSink,
                                            reinterpret_cast<void**>(&sink))))
      return false;
    sink->OnSetFocus(focus, nullptr);
    sink->Release();
    return true;
  }

 private:
  static constexpr DWORD kSinkCookie = 0x515;
  static constexpr DWORD kFocusSinkCookie = 0x516;
  LONG ref_count_{1};
  DWORD active_flags_{0};
  ITfKeyEventSink* key_sink_{nullptr};
  IUnknown* thread_sink_{nullptr};
  ITfThreadFocusSink* focus_sink_{nullptr};
};

// Document manager that only needs a COM identity: OnSetFocus compares and
// records it, and GetTop reports no context.
class MockDocumentMgr final : public ITfDocumentMgr {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfDocumentMgr) return E_NOINTERFACE;
    *ppv = static_cast<ITfDocumentMgr*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP CreateContext(TfClientId, DWORD, IUnknown*, ITfContext** pp,
                             TfEditCookie*) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP Push(ITfContext*) override { return E_NOTIMPL; }
  STDMETHODIMP Pop(DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP GetTop(ITfContext** pp) override {
    if (!pp) return E_INVALIDARG;
    *pp = top;
    if (!top) return E_NOTIMPL;
    top->AddRef();
    return S_OK;
  }
  // The top context; null: GetTop reports none.
  ITfContext* top{nullptr};
  STDMETHODIMP GetBase(ITfContext** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumContexts(IEnumTfContexts** pp) override {
    if (pp) *pp = nullptr;
    return E_NOTIMPL;
  }
};

bool ActivateAndReadUiLess(DWORD active_flags) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(active_flags);
  EXPECT_TRUE(SUCCEEDED(service.ActivateEx(&mock, mock.client_id, 0)));
  const bool ui_less = service.ui_less_mode();
  service.Deactivate();
  return ui_less;
}

}  // namespace

TEST(TsfTipActivateUiLessTest, UiElementEnabledOnlyFlagSetsUiLessMode) {
  EXPECT_TRUE(ActivateAndReadUiLess(TF_TMF_UIELEMENTENABLEDONLY));
}

TEST(TsfTipActivateUiLessTest, NoUiElementFlagLeavesUiLessModeFalse) {
  EXPECT_FALSE(ActivateAndReadUiLess(0));
}

TEST(TsfTipActivateUiLessTest, ActivateOpensClosedKeyboardCompartment) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/false);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), 1);
  EXPECT_EQ(mock.keyboard_compartment.last_writer(), mock.client_id);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

// DEV-2722 (legacy-parity-spec §4.1): the alnum or kana key may be held since
// before the activation, so its repeats are no double tap.
TEST(TsfTipActivateUiLessTest, AKeyHeldSinceBeforeTheActivationIsNoDoubleTap) {
  constexpr LPARAM kDown = (LPARAM{1} << 30) | 1;
  for (const WPARAM key : {WPARAM{VK_OEM_ATTN}, WPARAM{0xF2}}) {
    azookey::tsf::TextService service;
    MockThreadMgrEx mock(0, /*keyboard_open=*/true);
    service.set_key_repeat_for_test({true, 1, false});
    service.set_double_tap_now_for_test(10000);
    ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
    service.set_double_tap_now_for_test(10033);
    EXPECT_FALSE(service.take_double_tap_for_test(key, kDown));
    service.set_double_tap_now_for_test(10066);
    EXPECT_FALSE(service.take_double_tap_for_test(key, kDown));
    EXPECT_EQ(service.Deactivate(), S_OK);
  }
}

TEST(TsfTipActivateUiLessTest, ActivateOpensUnsetKeyboardCompartment) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/false);
  mock.keyboard_compartment.set_unset(true);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), 1);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ActivateLeavesOpenKeyboardCompartmentUnwritten) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/true);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), 0);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ActivateFollowsClosedCompartmentWhenOpenIsRefused) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/false);
  mock.keyboard_compartment.set_set_result(E_FAIL);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), 1);
  EXPECT_EQ(mock.keyboard_compartment.advise_count(), 1);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ActivateStaysOpenWhenUnsetCompartmentRefusesOpen) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/false);
  mock.keyboard_compartment.set_unset(true);
  mock.keyboard_compartment.set_set_result(E_FAIL);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), 1);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, KeyboardCompartmentNotifications) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/false);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.advise_count(), 1);

  mock.keyboard_compartment.SetOpen(false);
  EXPECT_FALSE(service.keyboard_open());
  mock.keyboard_compartment.SetOpen(true);
  EXPECT_TRUE(service.keyboard_open());
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(service.OnChange(GUID_NULL), S_OK);
  EXPECT_FALSE(service.keyboard_open());

  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_EQ(mock.keyboard_compartment.unadvise_count(), 1);
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_TRUE(service.keyboard_open());
}

TEST(TsfTipActivateUiLessTest, ToggleKeyboardOpenWritesCompartment) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  EXPECT_EQ(service.ToggleKeyboardOpen(), E_UNEXPECTED);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);

  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.last_writer(), mock.client_id);
  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  EXPECT_TRUE(service.keyboard_open());

  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_EQ(service.ToggleKeyboardOpen(), E_UNEXPECTED);
}

TEST(TsfTipActivateUiLessTest, OemEnlwCanReopenClosedKeyboard) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0, /*keyboard_open=*/false);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  mock.keyboard_compartment.SetOpen(false);
  ASSERT_FALSE(service.keyboard_open());
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(service.OnTestKeyDown(nullptr, VK_OEM_ENLW, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(nullptr, VK_OEM_ENLW, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

static void PressKey(azookey::tsf::TextService& service, WPARAM key, bool* test_eaten = nullptr,
                     bool* eaten_out = nullptr) {
  BOOL eaten = FALSE;
  ASSERT_EQ(service.OnTestKeyDown(nullptr, key, 0, &eaten), S_OK);
  if (test_eaten) *test_eaten = eaten != FALSE;
  eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(nullptr, key, 0, &eaten), S_OK);
  if (eaten_out) *eaten_out = eaten != FALSE;
}

TEST(TsfTipActivateUiLessTest, ImeOnKeyOpensAndDoesNotToggle) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  mock.keyboard_compartment.SetOpen(false);
  ASSERT_FALSE(service.keyboard_open());
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  bool test_eaten = false;
  bool eaten = false;
  PressKey(service, VK_IME_ON, &test_eaten, &eaten);
  EXPECT_TRUE(test_eaten);
  EXPECT_TRUE(eaten);
  EXPECT_TRUE(service.keyboard_open());
  const int writes = mock.keyboard_compartment.set_count();
  PressKey(service, VK_IME_ON, &test_eaten, &eaten);
  EXPECT_TRUE(eaten);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ImeOffKeyClosesAndDoesNotToggle) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  bool eaten = false;
  PressKey(service, VK_IME_OFF, nullptr, &eaten);
  EXPECT_TRUE(eaten);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.last_writer(), mock.client_id);
  const int writes = mock.keyboard_compartment.set_count();
  PressKey(service, VK_IME_OFF, nullptr, &eaten);
  EXPECT_TRUE(eaten);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ImeOnKeyLeavesAlphanumericMode) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  PressKey(service, VK_OEM_ATTN);
  ASSERT_TRUE(service.alnum_mode_for_test());
  const int writes = mock.keyboard_compartment.set_count();
  bool eaten = false;
  PressKey(service, VK_IME_ON, nullptr, &eaten);
  EXPECT_TRUE(eaten);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_FALSE(service.alnum_mode_for_test());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ImeOffKeyRightAfterFirstFocusIsNotUndone) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  PressKey(service, VK_IME_OFF);
  EXPECT_FALSE(service.keyboard_open());
  // A later close within the grace period is not reopened either.
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ImeOnKeyWhileOpenKeepsTheRestoreUndo) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  // Already on: the key changes nothing, so the input context restore that
  // follows is still undone once.
  PressKey(service, VK_IME_ON);
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ShiftedImeOffKeyIsNotAnOffKey) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  keyboard_state.SetDown(VK_SHIFT, true);
  PressKey(service, VK_IME_OFF);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, HostWithoutLangBarActivatesWithoutItem) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(service.input_mode_langbar_item_for_test(), nullptr);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, LangBarItemIsAddedOnActivateAndReleasedOnDeactivate) {
  MockLangBarItemMgr langbar;
  {
    azookey::tsf::TextService service;
    MockThreadMgrEx mock(0);
    mock.langbar = &langbar;
    ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
    EXPECT_EQ(langbar.add_count, 1);
    ASSERT_NE(langbar.button(), nullptr);
    TF_LANGBARITEMINFO info{};
    ASSERT_EQ(langbar.button()->GetInfo(&info), S_OK);
    EXPECT_TRUE(IsEqualGUID(info.guidItem, GUID_LBI_INPUTMODE));
    EXPECT_TRUE(IsEqualGUID(info.clsidService, azookey::tsf::kTextServiceClsid));
    EXPECT_EQ(service.Deactivate(), S_OK);
    EXPECT_EQ(langbar.remove_count, 1);
    EXPECT_EQ(service.input_mode_langbar_item_for_test(), nullptr);
  }
  // Only the mock's own reference is left, so no one else leaked one.
  EXPECT_EQ(langbar.DropItem(), 0u);
}

// DEV-2094 (tsf-deep-integration-spec §4.5): the thread focus sink is advised
// on activation and unadvised on deactivation. A host that refuses it still
// activates (the other tests' mock refuses it).
TEST(TsfTipActivateUiLessTest, ThreadFocusSinkIsAdvisedOnActivateAndUnadvisedOnDeactivate) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  mock.accept_thread_focus_sink = true;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(mock.focus_sink_advise_count, 1);
  ASSERT_TRUE(mock.has_focus_sink());
  // The sink msctf holds reaches the TIP: a prediction on screen goes.
  service.show_prediction_for_test({"可能", "かのう", 1.0, "model", ""});
  ASSERT_TRUE(service.prediction_window_visible_for_test());
  ASSERT_TRUE(mock.KillThreadFocus());
  EXPECT_TRUE(service.thread_focus_lost_for_test());
  EXPECT_FALSE(service.prediction_window_visible_for_test());
  ASSERT_TRUE(mock.SetThreadFocus());
  EXPECT_FALSE(service.thread_focus_lost_for_test());
  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_FALSE(mock.has_focus_sink());
}

TEST(TsfTipActivateUiLessTest, FailedLangBarAddDoesNotFailActivation) {
  MockLangBarItemMgr langbar;
  langbar.add_result = E_FAIL;
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  mock.langbar = &langbar;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(service.input_mode_langbar_item_for_test(), nullptr);
  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_EQ(langbar.remove_count, 0);
}

TEST(TsfTipActivateUiLessTest, LangBarItemFollowsOpenStateAndAlphanumericMode) {
  using azookey::tsf::InputModeIndicator;
  MockLangBarItemMgr langbar;
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  mock.langbar = &langbar;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  auto* item = service.input_mode_langbar_item_for_test();
  ASSERT_NE(item, nullptr);
  EXPECT_EQ(item->indicator(), InputModeIndicator::Hiragana);

  mock.keyboard_compartment.SetOpen(false);
  EXPECT_EQ(item->indicator(), InputModeIndicator::Direct);
  EXPECT_EQ(langbar.sink.updates, 1);
  EXPECT_EQ(langbar.sink.last_flags,
            static_cast<DWORD>(TF_LBI_ICON | TF_LBI_TEXT | TF_LBI_TOOLTIP));

  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  PressKey(service, VK_IME_ON);
  EXPECT_EQ(item->indicator(), InputModeIndicator::Hiragana);
  EXPECT_EQ(langbar.sink.updates, 2);
  PressKey(service, VK_OEM_ATTN);
  EXPECT_EQ(item->indicator(), InputModeIndicator::Alphanumeric);
  EXPECT_EQ(langbar.sink.updates, 3);
  BSTR text = nullptr;
  ASSERT_EQ(langbar.button()->GetText(&text), S_OK);
  EXPECT_STREQ(text, L"_A");
  SysFreeString(text);
  PressKey(service, VK_IME_ON);
  EXPECT_EQ(item->indicator(), InputModeIndicator::Hiragana);
  EXPECT_EQ(langbar.sink.updates, 4);
  // Focus moves without a state change notify nothing.
  MockDocumentMgr document;
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  EXPECT_EQ(langbar.sink.updates, 4);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, LangBarLeftClickTogglesAndRightClickDoesNothing) {
  MockLangBarItemMgr langbar;
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  mock.langbar = &langbar;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  ITfLangBarItemButton* button = langbar.button();
  ASSERT_NE(button, nullptr);

  ASSERT_EQ(button->OnClick(TF_LBI_CLK_RIGHT, POINT{}, nullptr), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  // A click right after the first focus is the user's choice, not a restore.
  ASSERT_EQ(button->OnClick(TF_LBI_CLK_LEFT, POINT{}, nullptr), S_OK);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(service.input_mode_langbar_item_for_test()->indicator(),
            azookey::tsf::InputModeIndicator::Direct);
  ASSERT_EQ(button->OnClick(TF_LBI_CLK_LEFT, POINT{}, nullptr), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
  // After deactivation the item the language bar still holds does nothing.
  ASSERT_EQ(button->OnClick(TF_LBI_CLK_LEFT, POINT{}, nullptr), S_OK);
  EXPECT_TRUE(service.keyboard_open());
}

TEST(TsfTipActivateUiLessTest, FirstFocusOpensKeyboardClosedBeforeFocus) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  // The input context restore can close the compartment before focus arrives.
  mock.keyboard_compartment.SetOpen(false);
  ASSERT_FALSE(service.keyboard_open());
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.last_writer(), mock.client_id);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, CloseRightAfterFirstFocusIsUndoneOnce) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  const int writes = mock.keyboard_compartment.set_count();
  // The restore can also arrive after the focus notification.
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes + 1);
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes + 1);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, ToggleAfterFirstFocusIsNotUndone) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, RefocusedDocumentKeepsClosedKeyboard) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr first;
  MockDocumentMgr second;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&first, nullptr), S_OK);
  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  ASSERT_FALSE(service.keyboard_open());

  ASSERT_EQ(service.OnSetFocus(&second, &first), S_OK);
  EXPECT_TRUE(service.keyboard_open());

  const int writes = mock.keyboard_compartment.set_count();
  ASSERT_EQ(service.OnSetFocus(&first, &second), S_OK);
  mock.keyboard_compartment.SetOpen(false);  // restore of the first context
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, CloseAfterFocusMovedAwayIsNotUndone) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr first;
  MockDocumentMgr second;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&first, nullptr), S_OK);
  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  ASSERT_EQ(service.OnSetFocus(&second, &first), S_OK);
  ASSERT_TRUE(service.keyboard_open());
  ASSERT_EQ(service.OnSetFocus(&first, &second), S_OK);
  const int writes = mock.keyboard_compartment.set_count();
  // The second document's pending reopen does not apply to the first one.
  mock.keyboard_compartment.SetOpen(false);
  EXPECT_FALSE(service.keyboard_open());
  EXPECT_EQ(mock.keyboard_compartment.set_count(), writes);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, UninitializedDocumentIsNewAgain) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  ASSERT_FALSE(service.keyboard_open());
  ASSERT_EQ(service.OnSetFocus(nullptr, &document), S_OK);
  ASSERT_EQ(service.OnUninitDocumentMgr(&document), S_OK);
  // A document manager created at the same address is a new input target.
  ASSERT_EQ(service.OnSetFocus(&document, nullptr), S_OK);
  EXPECT_TRUE(service.keyboard_open());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

namespace {

// The focused document's top context at the activation: it takes the text
// edit sink and counts the edit sessions asked of it, refusing them all.
class SessionCountingContext final : public ITfContext, public ITfSource {
 public:
  explicit SessionCountingContext(ITfDocumentMgr* document) : document_(document) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfContext)
      *ppv = static_cast<ITfContext*>(this);
    else if (riid == IID_ITfSource)
      *ppv = static_cast<ITfSource*>(this);
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP RequestEditSession(TfClientId, ITfEditSession*, DWORD, HRESULT* result) override {
    ++sessions;
    if (result) *result = E_FAIL;
    return E_FAIL;
  }
  STDMETHODIMP InWriteSession(TfClientId, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION*, ULONG*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP SetSelection(TfEditCookie, ULONG, const TF_SELECTION*) override { return E_NOTIMPL; }
  STDMETHODIMP GetStart(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetEnd(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetActiveView(ITfContextView**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumViews(IEnumTfContextViews**) override { return E_NOTIMPL; }
  STDMETHODIMP GetStatus(TF_STATUS*) override { return E_NOTIMPL; }
  STDMETHODIMP GetProperty(REFGUID, ITfProperty**) override { return E_NOTIMPL; }
  STDMETHODIMP GetAppProperty(REFGUID, ITfReadOnlyProperty**) override { return E_NOTIMPL; }
  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumProperties(IEnumTfProperties**) override { return E_NOTIMPL; }
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr** pp) override {
    if (!pp) return E_INVALIDARG;
    *pp = document_;
    document_->AddRef();
    return S_OK;
  }
  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP AdviseSink(REFIID riid, IUnknown* sink, DWORD* cookie) override {
    if (!sink || !cookie) return E_POINTER;
    if (riid != IID_ITfTextEditSink) return E_NOINTERFACE;
    *cookie = 0x2171;
    return S_OK;
  }
  STDMETHODIMP UnadviseSink(DWORD cookie) override {
    return cookie == 0x2171 ? S_OK : E_INVALIDARG;
  }

  int sessions{0};

 private:
  ITfDocumentMgr* document_;
};

}  // namespace

// app-profile-spec §13.4 (DEV-2171): ActivateEx asks no edit session of the
// focused document; the candidates ready message it posts reads the field,
// and a read refused there waits for the first key.
TEST(TsfTipActivateUiLessTest, TheFieldFocusedAtTheActivationIsReadOnlyAfterActivateExReturns) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  SessionCountingContext context(&document);
  document.top = &context;
  mock.focus = &document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(context.sessions, 0);
  ASSERT_TRUE(service.input_scope_field_read_after_activation_for_test());
  service.process_candidates_ready_for_test();
  EXPECT_GT(context.sessions, 0);
  EXPECT_FALSE(service.input_scope_field_read_after_activation_for_test());
  EXPECT_TRUE(service.input_scope_field_reprobe_for_test());
  EXPECT_EQ(service.Deactivate(), S_OK);
}

// app-profile-spec §13.4 (DEV-2171): a document that has focus at the
// activation is marked for a read once ActivateEx has returned, or before its
// first key; without one, the next focus reads it.
TEST(TsfTipActivateUiLessTest, ActivationWithAFocusedDocumentMarksItsFieldForALateRead) {
  {
    azookey::tsf::TextService service;
    MockThreadMgrEx mock(0);
    ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
    EXPECT_FALSE(service.input_scope_field_reprobe_for_test());
    EXPECT_EQ(service.Deactivate(), S_OK);
  }
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  MockDocumentMgr document;
  mock.focus = &document;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_TRUE(service.input_scope_field_reprobe_for_test());
  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_FALSE(service.input_scope_field_reprobe_for_test());
}

TEST(TsfTipActivateUiLessTest, ActivateExConvertsAllocationFailureAndRollsBackActivation) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  azookey::tsf::testing::FailNextComBoundaryAllocationForTest();
  EXPECT_EQ(service.ActivateEx(&mock, mock.client_id, 0), E_OUTOFMEMORY);
  azookey::tsf::testing::ClearComBoundaryAllocationFailureForTest();
  // The failed activation released the thread manager, so activating again is not E_UNEXPECTED.
  EXPECT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

TEST(TsfTipActivateUiLessTest, OnPushContextConvertsAllocationFailureToOutOfMemory) {
  azookey::tsf::TextService service;
  azookey::tsf::testing::FailNextComBoundaryAllocationForTest();
  EXPECT_EQ(service.OnPushContext(nullptr), E_OUTOFMEMORY);
  azookey::tsf::testing::ClearComBoundaryAllocationFailureForTest();
}

// Pins the F10 policy for one test: CI runs the suites in Debug and Release.
struct DebugWindowKeyGuard {
  explicit DebugWindowKeyGuard(bool enabled) {
    azookey::tsf::testing::SetDebugWindowKeyEnabledForTest(enabled);
  }
  ~DebugWindowKeyGuard() { azookey::tsf::testing::SetDebugWindowKeyEnabledForTest(std::nullopt); }
  DebugWindowKeyGuard(const DebugWindowKeyGuard&) = delete;
  DebugWindowKeyGuard& operator=(const DebugWindowKeyGuard&) = delete;
};

// legacy-parity-spec §8.1: when F10 is registered as a preserved key,
// OnPreservedKey owns the toggle and OnKeyDown only consumes the key.
TEST(TsfTipActivateUiLessTest, F10PreservedKeyOwnsTheDebugWindowToggle) {
  DebugWindowKeyGuard debug_build(true);
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  mock.preserve_result = S_OK;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(mock.preserve_calls, 1);
  EXPECT_TRUE(IsEqualGUID(mock.preserved_guid, azookey::tsf::kDebugWindowPreservedKeyGuid));
  EXPECT_EQ(mock.preserved_key.uVKey, static_cast<UINT>(VK_F10));
  EXPECT_EQ(mock.preserved_key.uModifiers, 0u);

  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(service.OnTestKeyDown(nullptr, VK_F10, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(nullptr, VK_F10, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  EXPECT_FALSE(service.debug_window_visible_for_test());
  eaten = FALSE;
  ASSERT_EQ(service.OnPreservedKey(nullptr, azookey::tsf::kDebugWindowPreservedKeyGuid, &eaten),
            S_OK);
  EXPECT_TRUE(eaten);
  EXPECT_TRUE(service.debug_window_visible_for_test());

  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_EQ(mock.unpreserve_calls, 1);
  EXPECT_TRUE(IsEqualGUID(mock.unpreserved_guid, azookey::tsf::kDebugWindowPreservedKeyGuid));
  EXPECT_FALSE(service.debug_window_visible_for_test());
}

// A release build registers no F10 preserved key and passes F10 through.
TEST(TsfTipActivateUiLessTest, ReleaseBuildRegistersNoF10PreservedKey) {
  DebugWindowKeyGuard release_build(false);
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  mock.preserve_result = S_OK;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(mock.preserve_calls, 0);

  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  BOOL eaten = TRUE;
  ASSERT_EQ(service.OnTestKeyDown(nullptr, VK_F10, 0, &eaten), S_OK);
  EXPECT_FALSE(eaten);
  eaten = TRUE;
  ASSERT_EQ(service.OnKeyDown(nullptr, VK_F10, 0, &eaten), S_OK);
  EXPECT_FALSE(eaten);
  EXPECT_FALSE(service.debug_window_visible_for_test());
  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_EQ(mock.unpreserve_calls, 0);
}

// proofread-view-spec §2.1: TSF reports a preserved key to the application as
// a key the IME handled even where the TIP leaves it, so Ctrl+Shift+Space is
// taken by the key sinks alone (DEV-2751).
TEST(TsfTipActivateUiLessTest, CtrlShiftSpaceIsNeverAPreservedKey) {
  for (const bool debug_build : {false, true}) {
    SCOPED_TRACE(debug_build);
    DebugWindowKeyGuard build(debug_build);
    azookey::tsf::TextService service;
    MockThreadMgrEx mock(0);
    mock.preserve_result = S_OK;
    ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
    // The one key a debug build preserves is F10.
    EXPECT_EQ(mock.preserve_calls, debug_build ? 1 : 0);
    EXPECT_NE(mock.preserved_key.uVKey, static_cast<UINT>(VK_SPACE));
    EXPECT_EQ(service.Deactivate(), S_OK);
    EXPECT_EQ(mock.unpreserve_calls, debug_build ? 1 : 0);
  }
}

// Only a registered key is unpreserved.
TEST(TsfTipActivateUiLessTest, RefusedPreservedKeyIsNotUnpreserved) {
  DebugWindowKeyGuard debug_build(true);
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);  // PreserveKey answers E_NOTIMPL.
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  EXPECT_EQ(mock.preserve_calls, 1);
  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_EQ(mock.unpreserve_calls, 0);
}

// A context the closed-keyboard decision never reads.
class UnusedContext : public ITfContext {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid != IID_IUnknown && riid != IID_ITfContext) return E_NOINTERFACE;
    *ppv = static_cast<ITfContext*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP RequestEditSession(TfClientId, ITfEditSession*, DWORD, HRESULT* result) override {
    ++uses;
    if (result) *result = E_FAIL;
    return E_NOTIMPL;
  }
  STDMETHODIMP InWriteSession(TfClientId, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION*, ULONG*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP SetSelection(TfEditCookie, ULONG, const TF_SELECTION*) override { return E_NOTIMPL; }
  STDMETHODIMP GetStart(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetEnd(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetActiveView(ITfContextView**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumViews(IEnumTfContextViews**) override { return E_NOTIMPL; }
  STDMETHODIMP GetStatus(TF_STATUS*) override { return E_NOTIMPL; }
  STDMETHODIMP GetProperty(REFGUID, ITfProperty**) override { return E_NOTIMPL; }
  STDMETHODIMP GetAppProperty(REFGUID, ITfReadOnlyProperty**) override { return E_NOTIMPL; }
  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumProperties(IEnumTfProperties**) override { return E_NOTIMPL; }
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr**) override { return E_NOTIMPL; }
  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**) override {
    return E_NOTIMPL;
  }

  int uses{0};
};

// This commit is held at RequestEditSession so its pending reading can be
// checked after a real ActivateEx. The document harness checks SetValue/Clear.
template <typename Fake>
class OwnedActivationFake final : public Fake {
 public:
  using Fake::Fake;
  STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG left = --references_;
    if (!left) delete this;
    return left;
  }

 private:
  ULONG references_{1};
};

TEST(TsfTipActivateUiLessTest, ImmersiveActiveFlagSuppressesPendingReading) {
  for (bool immersive : {false, true}) {
    Microsoft::WRL::ComPtr<OwnedActivationFake<MockThreadMgrEx>> manager;
    manager.Attach(new OwnedActivationFake<MockThreadMgrEx>(
        immersive ? TF_TMF_IMMERSIVEMODE : TF_TMF_UIELEMENTENABLEDONLY));
    Microsoft::WRL::ComPtr<OwnedActivationFake<UnusedContext>> context;
    context.Attach(new OwnedActivationFake<UnusedContext>());
    azookey::tsf::TextService service;
    ASSERT_EQ(service.ActivateEx(manager.Get(), manager.Get()->client_id,
                                 immersive ? 0 : TF_TMF_IMMERSIVEMODE),
              S_OK);
    ASSERT_EQ(service.immersive_mode_, immersive);
    service.commit_readings_.emplace_back().candidate.reading = "かな";
    EXPECT_EQ(service.request_commit_edit_session_for_test(context.Get()), E_NOTIMPL);
    EXPECT_EQ(service.commit_readings_.empty(), immersive);
    EXPECT_EQ(service.Deactivate(), S_OK);
  }
}

// With the IME closed the key belongs to the application.
TEST(TsfTipActivateUiLessTest, ClosedKeyboardLeavesCtrlShiftSpaceToTheApplication) {
  DebugWindowKeyGuard release_build(false);
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  mock.preserve_result = S_OK;
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  ASSERT_EQ(service.ToggleKeyboardOpen(), S_OK);
  ASSERT_FALSE(service.keyboard_open());
  UnusedContext context;
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  keyboard_state.SetDown(VK_CONTROL, true);
  keyboard_state.SetDown(VK_SHIFT, true);
  keyboard_state.Reapply();
  BOOL eaten = TRUE;
  ASSERT_EQ(service.OnTestKeyDown(&context, VK_SPACE, 0, &eaten), S_OK);
  EXPECT_FALSE(eaten);
  eaten = TRUE;
  ASSERT_EQ(service.OnKeyDown(&context, VK_SPACE, 0, &eaten), S_OK);
  EXPECT_FALSE(eaten);
  EXPECT_FALSE(service.proofread_capture_for_test());
  EXPECT_EQ(context.uses, 0);
  EXPECT_EQ(service.Deactivate(), S_OK);
}

namespace {

// DestroyWindow on the prompt window gives the activation back to the
// application, and msctf tells the thread-manager sink before DestroyWindow
// returns (DEV-2084). A hook on the window's WM_DESTROY stands in for that, so
// the window need not take the activation from the desktop.
struct PromptDestroyFocus {
  MockThreadMgrEx* thread_mgr{nullptr};
  MockDocumentMgr application;
  int destroyed{0};
  int told{0};
};
PromptDestroyFocus* g_prompt_destroy_focus = nullptr;

LRESULT CALLBACK TellFocusOnPromptDestroy(int code, WPARAM wparam, LPARAM lparam) {
  if (code == HC_ACTION && g_prompt_destroy_focus) {
    const auto* message = reinterpret_cast<const CWPSTRUCT*>(lparam);
    wchar_t name[32]{};
    if (message->message == WM_DESTROY && GetClassNameW(message->hwnd, name, 32) > 0 &&
        std::wstring_view(name) == L"AzooKeyPromptDialog") {
      auto& focus = *g_prompt_destroy_focus;
      ++focus.destroyed;
      if (focus.thread_mgr->NotifyFocus(&focus.application)) ++focus.told;
    }
  }
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

// Installs the hook for this thread and removes it however the test ends.
class ScopedPromptDestroyFocus {
 public:
  explicit ScopedPromptDestroyFocus(PromptDestroyFocus& focus) {
    g_prompt_destroy_focus = &focus;
    hook_ =
        SetWindowsHookExW(WH_CALLWNDPROC, &TellFocusOnPromptDestroy, nullptr, GetCurrentThreadId());
  }
  ~ScopedPromptDestroyFocus() {
    if (hook_) UnhookWindowsHookEx(hook_);
    g_prompt_destroy_focus = nullptr;
  }
  ScopedPromptDestroyFocus(const ScopedPromptDestroyFocus&) = delete;
  ScopedPromptDestroyFocus& operator=(const ScopedPromptDestroyFocus&) = delete;
  bool installed() const { return hook_ != nullptr; }

 private:
  HHOOK hook_{nullptr};
};

}  // namespace

// DEV-2084: closing the prompt window while active tells the focus sink, as
// msctf does; Deactivate closes it only after that sink is unadvised, so the
// notification cannot run inside a half-deactivated service.
TEST(TsfTipActivateUiLessTest, DeactivateClosesThePromptWindowAfterUnadvisingTheFocusSink) {
  azookey::tsf::TextService service;
  MockThreadMgrEx mock(0);
  ASSERT_EQ(service.ActivateEx(&mock, mock.client_id, 0), S_OK);
  service.set_prompt_dialog_hidden_for_test(true);
  PromptDestroyFocus focus;
  focus.thread_mgr = &mock;
  ScopedPromptDestroyFocus hook(focus);
  ASSERT_TRUE(hook.installed());
  // While active, closing the window reaches the sink (the Esc path).
  service.open_prompt_notice_for_test(nullptr);
  ASSERT_TRUE(service.prompt_dialog_for_test().IsOpen());
  service.cancel_magic_conversion_for_test();
  ASSERT_FALSE(service.prompt_dialog_for_test().IsOpen());
  ASSERT_EQ(focus.destroyed, 1);
  ASSERT_EQ(focus.told, 1);
  // Deactivate closes the window too, but no longer tells the service.
  service.open_prompt_notice_for_test(nullptr);
  ASSERT_TRUE(service.prompt_dialog_for_test().IsOpen());
  EXPECT_EQ(service.Deactivate(), S_OK);
  EXPECT_FALSE(service.prompt_dialog_for_test().IsOpen());
  EXPECT_EQ(focus.destroyed, 2);
  EXPECT_EQ(focus.told, 1);
}
