#include <Windows.h>
#include <ctffunc.h>
#include <gtest/gtest.h>
#include <msctf.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "KeyboardStateGuard.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/tsf/AiInputGuard.h"
#include "azookey/tsf/CandidateWindow.h"
#include "azookey/tsf/DpiScaling.h"
#include "azookey/tsf/ReconversionFunction.h"
#include "azookey/tsf/TextService.h"

namespace {

using azookey::tsf::test::KeyboardStateGuard;

class TestContext final : public ITfContext,
                          public ITfContextComposition,
                          public ITfInsertAtSelection {
 public:
  explicit TestContext(bool heap = false) : heap_(heap) {}
  TestContext(const TestContext&) = delete;
  TestContext& operator=(const TestContext&) = delete;
  ~TestContext() {
    if (placed) placed->Release();
    RunDeferred(false);
  }
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid == IID_ITfContextComposition && composable) {
      *out = static_cast<ITfContextComposition*>(this);
    } else if (iid == IID_ITfInsertAtSelection && selectable) {
      *out = static_cast<ITfInsertAtSelection*>(this);
    } else if (iid == IID_IUnknown || iid == IID_ITfContext) {
      *out = static_cast<ITfContext*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = --refs_;
    if (!refs && heap_) delete this;
    return refs;
  }
  STDMETHODIMP RequestEditSession(TfClientId, ITfEditSession* edit, DWORD flags,
                                  HRESULT* result) override {
    if (!result) return E_POINTER;
    flags_seen.push_back(flags);
    if (refused_requests > 0) {
      --refused_requests;
      *result = TF_E_LOCKED;
      return S_OK;
    }
    // Word outside its own calls: no synchronous lock, the rest queued (DEV-1652).
    if (refuse_sync && (flags & TF_ES_SYNC)) {
      *result = TF_E_SYNCHRONOUS;
      return S_OK;
    }
    if (refuse_sync && !(flags & TF_ES_SYNC)) {
      edit->AddRef();
      deferred.push_back(edit);
      *result = TF_S_ASYNC;
      return S_OK;
    }
    *result = permit ? Grant(edit) : TF_E_LOCKED;
    return S_OK;
  }
  // Runs (or, with `run` false, drops) the queued sessions, as the application
  // does when it grants the lock.
  void RunDeferred(bool run = true) {
    auto queued = std::move(deferred);
    deferred.clear();
    for (auto* edit : queued) {
      if (run) (void)Grant(edit);
      edit->Release();
    }
  }
  HRESULT Grant(ITfEditSession* edit) {
    ++lock;
    const HRESULT hr = edit->DoEditSession(1);
    if (auto then = std::exchange(after_lock, nullptr)) then();
    return hr;
  }
  STDMETHODIMP StartComposition(TfEditCookie, ITfRange* range, ITfCompositionSink* sink,
                                ITfComposition** out) override;
  STDMETHODIMP EnumCompositions(IEnumITfCompositionView**) override { return E_NOTIMPL; }
  STDMETHODIMP FindComposition(TfEditCookie, ITfRange*, IEnumITfCompositionView**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP TakeOwnership(TfEditCookie, ITfCompositionView*, ITfCompositionSink*,
                             ITfComposition**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP InsertTextAtSelection(TfEditCookie, DWORD, const WCHAR* value, LONG length,
                                     ITfRange** out) override;
  STDMETHODIMP InsertEmbeddedAtSelection(TfEditCookie, DWORD, IDataObject*, ITfRange**) override {
    return E_NOTIMPL;
  }
  // The page's caret goes behind the text an ended composition leaves. The
  // selection follows at once, or when the application reports it.
  void ReportPageCaret();
  // Whether text written now replaces its range.
  bool WritesInPlace() const { return !page_caret || (composition && composition_lock != lock); }
  STDMETHODIMP InWriteSession(TfClientId, BOOL* out) override {
    if (!out) return E_POINTER;
    *out = FALSE;
    return S_OK;
  }
  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG count, TF_SELECTION* out,
                            ULONG* fetched) override {
    if (!fetched) return E_POINTER;
    *fetched = 0;
    if (!selection || !count || !out) return E_NOTIMPL;
    out[0] = {};
    out[0].range = selection;
    selection->AddRef();
    *fetched = 1;
    return S_OK;
  }
  // With `selectable`, the range a TIP selects becomes the selection.
  STDMETHODIMP SetSelection(TfEditCookie, ULONG count, const TF_SELECTION* in) override {
    if (!selectable) return E_NOTIMPL;
    if (count != 1 || !in || !in[0].range) return E_INVALIDARG;
    if (placed) placed->Release();
    if (FAILED(in[0].range->Clone(&placed))) return E_FAIL;
    selection = placed;
    return S_OK;
  }
  STDMETHODIMP GetStart(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetEnd(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetActiveView(ITfContextView** out) override {
    if (!out) return E_POINTER;
    *out = view;
    if (!view) return E_NOTIMPL;
    view->AddRef();
    return S_OK;
  }
  STDMETHODIMP EnumViews(IEnumTfContextViews**) override { return E_NOTIMPL; }
  STDMETHODIMP GetStatus(TF_STATUS*) override { return E_NOTIMPL; }
  STDMETHODIMP GetProperty(REFGUID guid, ITfProperty** out) override {
    if (!out) return E_POINTER;
    *out = IsEqualGUID(guid, GUID_PROP_ATTRIBUTE) ? attribute : nullptr;
    if (!*out) return E_NOTIMPL;
    (*out)->AddRef();
    return S_OK;
  }
  STDMETHODIMP GetAppProperty(REFGUID, ITfReadOnlyProperty**) override { return E_NOTIMPL; }
  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumProperties(IEnumTfProperties**) override { return E_NOTIMPL; }
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr** out) override {
    if (!document) return E_NOTIMPL;
    document->AddRef();
    *out = document;
    return S_OK;
  }
  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**) override {
    return E_NOTIMPL;
  }

  ITfDocumentMgr* document{nullptr};
  bool permit{true};
  bool refuse_sync{false};
  std::vector<ITfEditSession*> deferred;
  bool selectable{false};
  ITfRange* selection{nullptr};
  ITfRange* placed{nullptr};
  ITfContextView* view{nullptr};
  ITfProperty* attribute{nullptr};
  std::vector<DWORD> flags_seen;
  bool composable{false};
  bool refuse_composition{false};
  int refused_requests{0};
  // Runs once, when the next lock has been released.
  std::function<void()> after_lock;
  // Set, the application is Chromium (DEV-2749): a selection the TIP places
  // never reaches the page, so text goes in at the page's own caret unless a
  // composition stood before the lock.
  std::optional<size_t> page_caret;
  // Chromium reports the caret an ended composition leaves only later.
  bool report_page_caret_later{false};
  int lock{0};
  int compositions_started{0};
  int composition_lock{0};
  size_t composition_end{0};
  std::shared_ptr<std::wstring> composition_text;
  ITfComposition* composition{nullptr};
  ITfCompositionSink* composition_sink{nullptr};

 private:
  bool heap_;
  ULONG refs_{1};
};

// The active view's answer for GetTextExt, as an application lays it out.
class TestView final : public ITfContextView {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfContextView) return E_NOINTERFACE;
    *out = static_cast<ITfContextView*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override { return --refs_; }
  STDMETHODIMP GetRangeFromPoint(TfEditCookie, const POINT*, DWORD, ITfRange** range) override {
    if (range) *range = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetTextExt(TfEditCookie, ITfRange* range, RECT* rect, BOOL* clipped) override {
    ++text_ext_calls;
    if (on_text_ext) on_text_ext();
    last_range = range;
    if (rect) *rect = text_ext;
    if (clipped) *clipped = FALSE;
    return text_ext_result;
  }
  STDMETHODIMP GetScreenExt(RECT* rect) override {
    if (rect) *rect = {};
    return E_NOTIMPL;
  }
  STDMETHODIMP GetWnd(HWND* out) override {
    if (!out) return E_POINTER;
    *out = window;
    return S_OK;
  }

  RECT text_ext{};
  HRESULT text_ext_result{S_OK};
  HWND window{nullptr};
  int text_ext_calls{0};
  std::function<void()> on_text_ext;
  ITfRange* last_range{nullptr};

 private:
  ULONG refs_{1};
};

class TestRange final : public ITfRange {
 public:
  TestRange(TestContext* context, std::shared_ptr<std::wstring> text, size_t start, size_t end,
            bool heap = false, size_t max_chunk = static_cast<size_t>(-1),
            std::shared_ptr<int> set_text_calls = {})
      : context_(context),
        text_(std::move(text)),
        start_(start),
        end_(end),
        heap_(heap),
        max_chunk_(max_chunk),
        set_text_calls_(set_text_calls ? std::move(set_text_calls) : std::make_shared<int>(0)) {}
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfRange) return E_NOINTERFACE;
    *out = static_cast<ITfRange*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = --refs_;
    if (!refs && heap_) delete this;
    return refs;
  }
  STDMETHODIMP GetText(TfEditCookie, DWORD flags, WCHAR* out, ULONG max, ULONG* length) override {
    if (!out || !length) return E_POINTER;
    const size_t size = std::min({static_cast<size_t>(max), end_ - start_, max_chunk_});
    std::copy_n(text_->data() + start_, size, out);
    *length = static_cast<ULONG>(size);
    if (flags & TF_TF_MOVESTART) start_ += size;
    return S_OK;
  }
  STDMETHODIMP SetText(TfEditCookie, DWORD, const WCHAR* value, LONG length) override {
    if (!value || length < 0) return E_INVALIDARG;
    ++*set_text_calls_;
    if (!context_->WritesInPlace()) {
      text_->insert(*context_->page_caret, value, length);
      return S_OK;
    }
    text_->replace(start_, end_ - start_, value, length);
    end_ = start_ + length;
    if (context_->composition) context_->composition_end = end_;
    return S_OK;
  }
  STDMETHODIMP GetFormattedText(TfEditCookie, IDataObject**) override { return E_NOTIMPL; }
  STDMETHODIMP GetEmbedded(TfEditCookie, REFGUID, REFIID, IUnknown**) override { return E_NOTIMPL; }
  STDMETHODIMP InsertEmbedded(TfEditCookie, DWORD, IDataObject*) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftStart(TfEditCookie, LONG desired, LONG* shifted, const TF_HALTCOND*) override {
    if (!shifted) return E_POINTER;
    const LONG actual =
        std::clamp(desired, -static_cast<LONG>(start_), static_cast<LONG>(end_ - start_));
    start_ = static_cast<size_t>(static_cast<LONG>(start_) + actual);
    *shifted = actual;
    return S_OK;
  }
  STDMETHODIMP ShiftEnd(TfEditCookie, LONG desired, LONG* shifted, const TF_HALTCOND*) override {
    if (!shifted) return E_POINTER;
    const LONG actual = std::clamp(desired, -static_cast<LONG>(end_ - start_),
                                   static_cast<LONG>(text_->size() - end_));
    end_ = static_cast<size_t>(static_cast<LONG>(end_) + actual);
    *shifted = actual;
    return S_OK;
  }
  STDMETHODIMP ShiftStartToRange(TfEditCookie, ITfRange*, TfAnchor) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftEndToRange(TfEditCookie, ITfRange*, TfAnchor) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftStartRegion(TfEditCookie, TfShiftDir, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftEndRegion(TfEditCookie, TfShiftDir, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP IsEmpty(TfEditCookie, BOOL* out) override {
    if (!out) return E_POINTER;
    *out = start_ == end_ ? TRUE : FALSE;
    return S_OK;
  }
  STDMETHODIMP Collapse(TfEditCookie, TfAnchor anchor) override {
    if (!context_->selectable) return E_NOTIMPL;
    if (anchor == TF_ANCHOR_START) {
      end_ = start_;
    } else {
      start_ = end_;
    }
    return S_OK;
  }
  STDMETHODIMP IsEqualStart(TfEditCookie, ITfRange* range, TfAnchor anchor, BOOL* equal) override {
    if (!equal || !range) return E_INVALIDARG;
    const auto* other = dynamic_cast<TestRange*>(range);
    if (!other || context_ != other->context_ || text_ != other->text_) return E_INVALIDARG;
    *equal = start_ == (anchor == TF_ANCHOR_START ? other->start_ : other->end_);
    return S_OK;
  }
  STDMETHODIMP IsEqualEnd(TfEditCookie, ITfRange* range, TfAnchor anchor, BOOL* equal) override {
    if (!equal || !range) return E_INVALIDARG;
    const auto* other = dynamic_cast<TestRange*>(range);
    if (!other || context_ != other->context_ || text_ != other->text_) return E_INVALIDARG;
    *equal = end_ == (anchor == TF_ANCHOR_START ? other->start_ : other->end_);
    return S_OK;
  }
  STDMETHODIMP CompareStart(TfEditCookie, ITfRange*, TfAnchor, LONG*) override { return E_NOTIMPL; }
  STDMETHODIMP CompareEnd(TfEditCookie, ITfRange*, TfAnchor, LONG*) override { return E_NOTIMPL; }
  STDMETHODIMP AdjustForInsert(TfEditCookie, ULONG, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP GetGravity(TfGravity*, TfGravity*) override { return E_NOTIMPL; }
  STDMETHODIMP SetGravity(TfEditCookie, TfGravity, TfGravity) override { return E_NOTIMPL; }
  STDMETHODIMP Clone(ITfRange** out) override {
    if (!out) return E_POINTER;
    *out = new TestRange(context_, text_, start_, end_, true, max_chunk_, set_text_calls_);
    return S_OK;
  }
  STDMETHODIMP GetContext(ITfContext** out) override {
    if (!out) return E_POINTER;
    *out = context_;
    context_->AddRef();
    return S_OK;
  }

  int set_text_calls() const { return *set_text_calls_; }
  const std::shared_ptr<std::wstring>& text() const { return text_; }
  size_t start() const { return start_; }
  size_t end() const { return end_; }

 private:
  TestContext* context_;
  std::shared_ptr<std::wstring> text_;
  size_t start_;
  size_t end_;
  bool heap_;
  size_t max_chunk_;
  std::shared_ptr<int> set_text_calls_;
  ULONG refs_{1};
};

class TestComposition final : public ITfComposition {
 public:
  TestComposition(TestContext* context, ITfRange* range, ITfCompositionSink* sink)
      : context_(context), sink_(sink) {
    (void)range->Clone(&range_);
    sink_->AddRef();
    context_->composition = this;
    context_->composition_sink = sink_;
  }
  ~TestComposition() {
    range_->Release();
    sink_->Release();
  }
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfComposition) return E_NOINTERFACE;
    *out = static_cast<ITfComposition*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = --refs_;
    if (!refs) delete this;
    return refs;
  }
  STDMETHODIMP GetRange(ITfRange** out) override { return range_->Clone(out); }
  STDMETHODIMP ShiftStart(TfEditCookie, ITfRange*) override { return E_NOTIMPL; }
  STDMETHODIMP ShiftEnd(TfEditCookie, ITfRange*) override { return E_NOTIMPL; }
  // Chromium commits the document's text from the composition's start to the
  // selection's, or to the selection's end when both start alike, in place of
  // the composition. So a selection that ends elsewhere loses or repeats text.
  STDMETHODIMP EndComposition(TfEditCookie) override {
    if (context_->composition != this) return E_UNEXPECTED;
    context_->composition = nullptr;
    if (!context_->page_caret) return S_OK;
    auto& text = *context_->composition_text;
    const size_t start = static_cast<TestRange*>(range_)->start();
    const auto* selected = static_cast<TestRange*>(context_->selection);
    size_t kept = std::wstring::npos;
    if (selected && selected->start() == start)
      kept = selected->end() - start;
    else if (selected && selected->start() > start)
      kept = selected->start() - start;
    const std::wstring committed = text.substr(start, kept);
    text.replace(start, context_->composition_end - start, committed);
    context_->page_caret = start + committed.size();
    if (!context_->report_page_caret_later) context_->ReportPageCaret();
    return S_OK;
  }

 private:
  TestContext* context_;
  ITfRange* range_{nullptr};
  ITfCompositionSink* sink_;
  ULONG refs_{1};
};

STDMETHODIMP TestContext::StartComposition(TfEditCookie, ITfRange* range, ITfCompositionSink* sink,
                                           ITfComposition** out) {
  // TSF refuses a composition without a sink.
  if (!range || !sink || !out) return E_INVALIDARG;
  *out = nullptr;
  if (refuse_composition) return S_OK;
  ++compositions_started;
  composition_lock = lock;
  composition_text = static_cast<TestRange*>(range)->text();
  composition_end = static_cast<TestRange*>(range)->end();
  *out = new TestComposition(this, range, sink);
  return S_OK;
}

void TestContext::ReportPageCaret() {
  if (placed) placed->Release();
  placed = new TestRange(this, composition_text, *page_caret, *page_caret, true);
  selection = placed;
}

// Chromium deletes back from the page's caret, so a selection that ends there
// is replaced in place without a composition too.
STDMETHODIMP TestContext::InsertTextAtSelection(TfEditCookie, DWORD, const WCHAR* value,
                                                LONG length, ITfRange** out) {
  if (!out || !value || length < 0 || !selection) return E_INVALIDARG;
  auto* selected = static_cast<TestRange*>(selection);
  const auto text = selected->text();
  const size_t start = selected->start();
  if (page_caret && *page_caret != selected->end()) {
    text->insert(*page_caret, value, length);
  } else {
    text->replace(start, selected->end() - start, value, length);
    if (page_caret) page_caret = start + length;
  }
  *out = new TestRange(this, text, start, start + length, true);
  return S_OK;
}

// The display attribute of the text, as the application reads it.
class TestAttribute final : public ITfProperty {
 public:
  STDMETHODIMP QueryInterface(REFIID, void** out) override {
    if (out) *out = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP GetType(GUID*) override { return E_NOTIMPL; }
  STDMETHODIMP EnumRanges(TfEditCookie, IEnumTfRanges**, ITfRange*) override { return E_NOTIMPL; }
  STDMETHODIMP GetValue(TfEditCookie, ITfRange*, VARIANT*) override { return E_NOTIMPL; }
  STDMETHODIMP GetContext(ITfContext**) override { return E_NOTIMPL; }
  STDMETHODIMP FindRange(TfEditCookie, ITfRange*, ITfRange**, TfAnchor) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP SetValueStore(TfEditCookie, ITfRange*, ITfPropertyStore*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP SetValue(TfEditCookie, ITfRange* range, const VARIANT* value) override {
    const auto* underlined = static_cast<TestRange*>(range);
    start = underlined->start();
    end = underlined->end();
    atom = static_cast<TfGuidAtom>(value->lVal);
    return S_OK;
  }
  STDMETHODIMP Clear(TfEditCookie, ITfRange*) override {
    atom = TF_INVALID_GUIDATOM;
    return S_OK;
  }

  size_t start{0};
  size_t end{0};
  TfGuidAtom atom{TF_INVALID_GUIDATOM};
};

// A hidden window of the class Chromium's views and Electron's use.
class ChromiumWindow {
 public:
  explicit ChromiumWindow(const wchar_t* name = L"Chrome_WidgetWin_1") : name_(name) {
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = DefWindowProcW;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = name_;
    RegisterClassW(&window_class);
    hwnd = CreateWindowExW(0, name_, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                           window_class.hInstance, nullptr);
  }
  ~ChromiumWindow() {
    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassW(name_, GetModuleHandleW(nullptr));
  }
  ChromiumWindow(const ChromiumWindow&) = delete;
  ChromiumWindow& operator=(const ChromiumWindow&) = delete;
  HWND hwnd{nullptr};

 private:
  const wchar_t* name_;
};

class ChangedSelectionRecord final : public ITfEditRecord {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfEditRecord) return E_NOINTERFACE;
    *out = static_cast<ITfEditRecord*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override { return --refs_; }
  STDMETHODIMP GetSelectionStatus(BOOL* changed) override {
    if (!changed) return E_POINTER;
    *changed = TRUE;
    return S_OK;
  }
  STDMETHODIMP GetTextAndPropertyUpdates(DWORD, const GUID**, ULONG, IEnumTfRanges**) override {
    return E_NOTIMPL;
  }

 private:
  ULONG refs_{1};
};

class HostReplyGate {
 public:
  void BlockUntilReleased() {
    std::unique_lock lock(mutex_);
    arrived_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this] { return released_; });
  }
  bool WaitForArrival() {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(3), [this] { return arrived_; });
  }
  void Release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool arrived_{false};
  bool released_{false};
};

struct ReleaseHostReplyOnExit {
  HostReplyGate& gate;
  ~ReleaseHostReplyOnExit() { gate.Release(); }
};

TEST(ReconversionFunctionTest, QueryRangeExpandsCaretToJapaneseWord) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"abc明日xyz");
  TestRange range(&context, text, 5, 5);
  auto* function = new azookey::tsf::ReconversionFunction(1, {});
  ITfRange* expanded = nullptr;
  BOOL convertible = FALSE;
  ASSERT_EQ(function->QueryRange(&range, &expanded, &convertible), S_OK);
  ASSERT_EQ(convertible, TRUE);
  ASSERT_NE(expanded, nullptr);
  WCHAR buffer[16] = {};
  ULONG length = 0;
  ASSERT_EQ(expanded->GetText(1, 0, buffer, 16, &length), S_OK);
  EXPECT_EQ(std::wstring(buffer, length), L"明日");
  EXPECT_EQ(context.flags_seen[0], TF_ES_SYNC | TF_ES_READ);
  expanded->Release();
  function->Release();
}

TEST(ReconversionFunctionTest, CandidateListAndReconvertUseProviderAndEditSession) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  std::wstring seen;
  auto* function = new azookey::tsf::ReconversionFunction(
      1, [&](ITfRange*, const std::wstring& surface, std::vector<std::wstring>& candidates) {
        seen = surface;
        candidates = {L"あした", L"アシタ"};
        return S_OK;
      });
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  EXPECT_EQ(seen, L"明日");
  ULONG count = 0;
  ASSERT_EQ(list->GetCandidateNum(&count), S_OK);
  EXPECT_EQ(count, 2u);
  ITfCandidateString* candidate = nullptr;
  ASSERT_EQ(list->GetCandidate(1, &candidate), S_OK);
  BSTR value = nullptr;
  ASSERT_EQ(candidate->GetString(&value), S_OK);
  EXPECT_STREQ(value, L"アシタ");
  SysFreeString(value);
  candidate->Release();
  IEnumTfCandidates* enumeration = nullptr;
  ASSERT_EQ(list->EnumCandidates(&enumeration), S_OK);
  ITfCandidateString* first = nullptr;
  ULONG fetched = 0;
  EXPECT_EQ(enumeration->Next(1, &first, &fetched), S_OK);
  EXPECT_EQ(fetched, 1u);
  first->Release();
  enumeration->Release();
  EXPECT_EQ(list->SetResult(1, CAND_SELECTED), S_OK);
  EXPECT_EQ(*text, L"明日");
  EXPECT_EQ(list->SetResult(1, CAND_FINALIZED), S_OK);
  EXPECT_EQ(*text, L"アシタ");
  *text = L"明日";
  list->Release();
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  *text = L"昨日";
  EXPECT_EQ(list->SetResult(0, CAND_FINALIZED), TF_E_NOCONVERSION);
  EXPECT_EQ(*text, L"昨日");
  *text = L"明日";
  list->Release();
  ASSERT_EQ(function->Reconvert(&range), S_OK);
  EXPECT_EQ(*text, L"あした");
  EXPECT_EQ(context.flags_seen.back(), TF_ES_SYNC | TF_ES_READWRITE);
  function->Release();
}

TEST(ReconversionFunctionTest, PartialTextReadsCannotReplaceChangedRangeByMatchingPrefix) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日甲");
  TestRange range(&context, text, 0, 3, false, 1);
  std::wstring supplied_surface;
  auto* function = new azookey::tsf::ReconversionFunction(
      1, [&](ITfRange*, const std::wstring& surface, std::vector<std::wstring>& candidates) {
        supplied_surface = surface;
        candidates = {L"あした"};
        return S_OK;
      });
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  EXPECT_EQ(supplied_surface, L"明日甲");
  *text = L"明日乙";
  EXPECT_EQ(list->SetResult(0, CAND_FINALIZED), TF_E_NOCONVERSION);
  EXPECT_EQ(*text, L"明日乙");
  list->Release();
  function->Release();
}

TEST(ReconversionFunctionTest, NoConversionAndDeniedEditDoNotChangeText) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"123");
  TestRange range(&context, text, 0, 3);
  auto* function = new azookey::tsf::ReconversionFunction(1, {});
  ITfRange* expanded = reinterpret_cast<ITfRange*>(1);
  BOOL convertible = TRUE;
  EXPECT_EQ(function->QueryRange(&range, &expanded, &convertible), S_OK);
  EXPECT_EQ(expanded, nullptr);
  EXPECT_EQ(convertible, FALSE);
  context.permit = false;
  EXPECT_EQ(function->Reconvert(&range), TF_E_LOCKED);
  EXPECT_EQ(*text, L"123");
  function->Release();
}

TEST(ReconversionFunctionTest, ConversionKeyReconvertsSelectedRange) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  auto* function = new azookey::tsf::ReconversionFunction(
      1, [](ITfRange*, const std::wstring& surface, std::vector<std::wstring>& candidates) {
        EXPECT_EQ(surface, L"明日");
        candidates = {L"あした"};
        return S_OK;
      });
  EXPECT_EQ(function->ReconvertSelection(&context), S_OK);
  EXPECT_EQ(*text, L"あした");
  function->Release();
}

TEST(ReconversionFunctionTest, SelectedConvertKeyQueuesHostWorkWithoutDeletingText) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(service.OnTestKeyDown(&context, VK_CONVERT, 0, &eaten), S_OK);
  EXPECT_EQ(eaten, TRUE);
  eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(&context, VK_CONVERT, 0, &eaten), S_OK);
  EXPECT_EQ(eaten, TRUE);
  EXPECT_EQ(service.pending_reconversion_surface_for_test(), "明日");
  EXPECT_EQ(*text, L"明日");
  service.Deactivate();
}

TEST(ReconversionFunctionTest, FunctionProviderUsesOnlyMatchingNonsecureCache) {
  TestContext context;
  TestContext other_context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  TestRange other_range(&other_context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_reconversion_cache_for_test(&context, L"明日", {L"あした", L"アシタ"});
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  ULONG count = 0;
  ASSERT_EQ(list->GetCandidateNum(&count), S_OK);
  EXPECT_EQ(count, 2u);
  list->Release();
  list = nullptr;
  EXPECT_EQ(function->GetReconversion(&other_range, &list), TF_E_NOCONVERSION);
  EXPECT_EQ(list, nullptr);
  *text = L"昨日";
  EXPECT_EQ(function->GetReconversion(&range, &list), TF_E_NOCONVERSION);
  EXPECT_EQ(list, nullptr);
  *text = L"明日";
  service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
  EXPECT_EQ(function->GetReconversion(&range, &list), TF_E_NOCONVERSION);
  EXPECT_EQ(list, nullptr);
  function->Release();
  service.Deactivate();
}

TEST(ReconversionFunctionTest, RightClickReconvertOnPrefetchedCacheOpensCandidateUi) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_text_edit_context_for_test(&context);
  service.set_reconversion_cache_for_test(&context, L"明日", {L"あした", L"明日"});
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  // DEV-1486: a prefetched cache must not let Reconvert replace the selection
  // with the first candidate; the user chooses in the azooKey candidate UI.
  EXPECT_EQ(function->Reconvert(&range), S_OK);
  EXPECT_EQ(*text, L"明日");
  EXPECT_EQ(range.set_text_calls(), 0);
  EXPECT_TRUE(service.has_reconversion_ui_for_test());
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  ULONG count = 0;
  ASSERT_EQ(list->GetCandidateNum(&count), S_OK);
  EXPECT_EQ(count, 1u);
  list->Release();
  function->Release();
  service.Deactivate();
}

TEST(ReconversionFunctionTest, SameSurfaceAtDifferentPositionCannotUseCacheOrStartHostWork) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日、明日");
  TestRange first(&context, text, 0, 2);
  TestRange second(&context, text, 3, 5);
  context.selection = &second;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_text_edit_context_for_test(&context);
  service.set_reconversion_cache_for_test(&context, L"明日", {L"あした"});
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  ITfCandidateList* list = nullptr;
  EXPECT_EQ(function->GetReconversion(&first, &list), TF_E_NOCONVERSION);
  EXPECT_EQ(list, nullptr);
  service.set_reconversion_cache_for_test(&context, L"", {});
  EXPECT_EQ(function->GetReconversion(&first, &list), TF_E_NOCONVERSION);
  EXPECT_EQ(list, nullptr);
  EXPECT_TRUE(service.pending_reconversion_surface_for_test().empty());
  ASSERT_EQ(function->GetReconversion(&second, &list), S_OK);
  ASSERT_NE(list, nullptr);
  EXPECT_EQ(service.pending_reconversion_surface_for_test(), "明日");
  list->Release();
  function->Release();
  service.Deactivate();
}

// DEV-1652: Word grants a synchronous lock while it calls GetReconversion, but
// not when the Host's answer arrives later. The candidates still open, from a
// queued session that rereads the range, and only while it is unchanged.
enum class DeferredShowChange { None, Text, Selection, Deactivate };

void VerifyHostCandidatesShowWithoutSynchronousLock(DeferredShowChange change) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日別");
  TestRange range(&context, text, 0, 2);
  TestRange moved(&context, text, 3, 3);
  context.selection = &range;
  azookey::tsf::TextService service;
  // A queued session holds the service: drop it first if an assertion returns early.
  struct DropQueuedSessions {
    TestContext& context;
    ~DropQueuedSessions() { context.RunDeferred(false); }
  } drop_queued{context};
  service.set_foreground_app_for_test({"winword.exe", "Word", true});
  service.set_text_edit_context_for_test(&context);
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  list->Release();
  function->Release();
  ASSERT_EQ(service.pending_reconversion_surface_for_test(), "明日");

  context.refuse_sync = true;
  const size_t requests_before = context.flags_seen.size();
  const uint64_t generation = service.reconversion_generation_for_test();
  service.deliver_reconversion_result_for_test({L"あした", L"明晩"}, "あした");
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  ASSERT_EQ(context.deferred.size(), 1u);
  // The show path asks for no synchronous lock at all.
  ASSERT_EQ(context.flags_seen.size(), requests_before + 1);
  EXPECT_EQ(context.flags_seen.back(), static_cast<DWORD>(TF_ES_ASYNCDONTCARE | TF_ES_READ));

  switch (change) {
    case DeferredShowChange::None:
      break;
    case DeferredShowChange::Text:
      (*text)[1] = L'晩';
      break;
    case DeferredShowChange::Selection: {
      context.selection = &moved;
      ChangedSelectionRecord record;
      ASSERT_EQ(service.OnEndEdit(&context, 1, &record), S_OK);
      break;
    }
    case DeferredShowChange::Deactivate:
      service.Deactivate();
      break;
  }
  context.RunDeferred();
  if (change == DeferredShowChange::None) {
    ASSERT_TRUE(service.has_reconversion_ui_for_test());
    EXPECT_EQ(service.reconversion_shown_candidates_for_test(),
              (std::vector<std::wstring>{L"あした", L"明晩"}));
  } else {
    EXPECT_FALSE(service.has_reconversion_ui_for_test());
    // The open range was released rather than left waiting for a list.
    EXPECT_GT(service.reconversion_generation_for_test(), generation);
  }
  EXPECT_EQ(range.set_text_calls(), 0);
  context.refuse_sync = false;
  service.Deactivate();
}

TEST(ReconversionFunctionTest, HostCandidatesShowFromQueuedSessionWhenSyncLockIsRefused) {
  VerifyHostCandidatesShowWithoutSynchronousLock(DeferredShowChange::None);
}

TEST(ReconversionFunctionTest, QueuedShowSessionDropsCandidatesForChangedRangeOrService) {
  for (const auto change :
       {DeferredShowChange::Text, DeferredShowChange::Selection, DeferredShowChange::Deactivate}) {
    SCOPED_TRACE(static_cast<int>(change));
    VerifyHostCandidatesShowWithoutSynchronousLock(change);
  }
}

// DEV-1937: Word's context menu leaves the cursor on its item and no caret, so
// the candidate window anchors on the reconverted range's extent.
BOOL WINAPI CursorOnTheMenuItem(POINT* point) {
  if (!point) return FALSE;
  *point = {900, 700};
  return TRUE;
}

BOOL WINAPI ShiftToPhysical(HWND, POINT* point) {
  if (!point) return FALSE;
  point->x += 10;
  point->y += 20;
  return TRUE;
}

UINT ScaleAt100Percent(POINT) { return 100; }

struct NoCaretCursorOnMenu {
  NoCaretCursorOnMenu() {
    azookey::tsf::testing::SetCaretWin32ApiForTest(nullptr, nullptr, &CursorOnTheMenuItem,
                                                   &ShiftToPhysical, &ScaleAt100Percent);
  }
  ~NoCaretCursorOnMenu() { azookey::tsf::testing::ClearCaretWin32ApiForTest(); }
};

enum class MissingExtent { NoView, NoLayout, Failed, EmptyRect };

void VerifyReconversionAnchorsOnTheRange(MissingExtent missing) {
  NoCaretCursorOnMenu caret_api;
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日、今日");
  TestRange first(&context, text, 0, 2);
  TestRange second(&context, text, 3, 5);
  TestView view;
  view.window = reinterpret_cast<HWND>(static_cast<INT_PTR>(0x1937));
  if (missing != MissingExtent::NoView) context.view = &view;
  view.text_ext_result = missing == MissingExtent::NoLayout ? TS_E_NOLAYOUT
                         : missing == MissingExtent::Failed ? E_FAIL
                                                            : S_OK;
  view.text_ext = missing == MissingExtent::EmptyRect ? RECT{40, 50, 40, 50} : RECT{};
  context.selection = &first;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"winword.exe", "Word", true});
  service.set_text_edit_context_for_test(&context);
  ASSERT_TRUE(service.create_candidate_window_for_test());
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  const auto open = [&](ITfRange* range, const char* surface) {
    ITfCandidateList* list = nullptr;
    ASSERT_EQ(function->GetReconversion(range, &list), S_OK);
    ASSERT_NE(list, nullptr);
    list->Release();
    ASSERT_EQ(service.pending_reconversion_surface_for_test(), surface);
    service.deliver_reconversion_result_for_test({L"候補"}, "こうほ");
    ASSERT_TRUE(service.has_reconversion_ui_for_test());
  };

  // Without an extent the cursor stands in, a caret height below it.
  ASSERT_NO_FATAL_FAILURE(open(&first, "明日"));
  POINT anchor = azookey::tsf::CandidateWindow::LastMonitorPointForTest();
  EXPECT_EQ(anchor.x, 900);
  EXPECT_EQ(anchor.y, 716);

  // The next range's extent wins over the point the first one fell back to.
  context.selection = &second;
  ChangedSelectionRecord record;
  ASSERT_EQ(service.OnEndEdit(&context, 1, &record), S_OK);
  ASSERT_FALSE(service.has_reconversion_ui_for_test());
  context.view = &view;
  view.text_ext_result = S_OK;
  view.text_ext = {40, 50, 120, 74};
  const int calls_before = view.text_ext_calls;
  ASSERT_NO_FATAL_FAILURE(open(&second, "今日"));
  EXPECT_GT(view.text_ext_calls, calls_before);
  anchor = azookey::tsf::CandidateWindow::LastMonitorPointForTest();
  // The extent's bottom-left, converted from the view window's logical point.
  EXPECT_EQ(anchor.x, 50);
  EXPECT_EQ(anchor.y, 94);
  function->Release();
  service.Deactivate();
}

// DEV-2104: low on the screen, the list flips over the range's extent: its
// bottom meets the extent's top, not caret_gap above the bottom-left.
struct ScopedCandidateWindowGeometry {
  ScopedCandidateWindowGeometry(UINT dpi, RECT work_area) {
    azookey::tsf::CandidateWindow::SetMonitorDpiForTest(dpi);
    azookey::tsf::CandidateWindow::SetWorkAreaForTest(work_area);
  }
  ~ScopedCandidateWindowGeometry() {
    azookey::tsf::CandidateWindow::SetWorkAreaForTest({});
    azookey::tsf::CandidateWindow::SetMonitorDpiForTest(0);
  }
};

TEST(ReconversionFunctionTest, CandidateWindowFlipsOverTheReconvertedRange) {
  NoCaretCursorOnMenu caret_api;
  // Six pixels below the range: the list goes above it.
  const ScopedCandidateWindowGeometry geometry(96, {0, 0, 1920, 100});
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日、今日");
  TestRange range(&context, text, 0, 2);
  TestView view;
  view.window = reinterpret_cast<HWND>(static_cast<INT_PTR>(0x2104));
  view.text_ext_result = S_OK;
  view.text_ext = {40, 50, 120, 74};  // {50, 70, 130, 94} once converted.
  context.view = &view;
  context.selection = &range;
  {
    azookey::tsf::TextService service;
    service.set_foreground_app_for_test({"winword.exe", "Word", true});
    service.set_text_edit_context_for_test(&context);
    ASSERT_TRUE(service.create_candidate_window_for_test());
    IUnknown* unknown = nullptr;
    ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
    ITfFnReconversion* function = nullptr;
    ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
              S_OK);
    unknown->Release();
    ITfCandidateList* list = nullptr;
    ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
    ASSERT_NE(list, nullptr);
    list->Release();
    service.deliver_reconversion_result_for_test({L"候補"}, "こうほ");
    ASSERT_TRUE(service.has_reconversion_ui_for_test());
    const HWND hwnd = service.candidate_window_for_test().hwnd_for_test();
    ASSERT_TRUE(IsWindowVisible(hwnd));
    RECT bounds{};
    {
      // Physical pixels, as the window was placed; a DPI unaware thread reads them scaled.
      const azookey::tsf::ScopedPerMonitorDpiAwareness physical;
      ASSERT_TRUE(GetWindowRect(hwnd, &bounds));
    }
    EXPECT_EQ(bounds.bottom, 70);
    EXPECT_EQ(bounds.left, 50);
    function->Release();
    service.Deactivate();
  }
}

TEST(ReconversionFunctionTest, CandidateWindowAnchorsOnTheReconvertedRange) {
  for (const auto missing : {MissingExtent::NoView, MissingExtent::NoLayout, MissingExtent::Failed,
                             MissingExtent::EmptyRect}) {
    SCOPED_TRACE(static_cast<int>(missing));
    VerifyReconversionAnchorsOnTheRange(missing);
  }
}

// DEV-1926: a click on the candidate window arrives outside any application
// callback, where Word refuses a synchronous lock, so the choice replaces the
// range from a queued session, as a key does where the lock is granted.
class WordReconversionChoice {
 public:
  WordReconversionChoice()
      : text(std::make_shared<std::wstring>(L"明日別")),
        range(&context, text, 0, 2),
        moved(&context, text, 3, 3) {
    context.selection = &range;
    service.set_foreground_app_for_test({"winword.exe", "Word", true});
    service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal"}})");
    service.set_commit_correction_supported_for_test(true);
    service.set_text_edit_context_for_test(&context);
  }
  ~WordReconversionChoice() {
    // A queued session holds the service: drop it before the service goes.
    context.RunDeferred(false);
    service.Deactivate();
  }
  // Opens the Host's candidates {あした, 明晩} the way Word shows them.
  void Open(std::vector<std::wstring> candidates = {L"あした", L"明晩"}) {
    IUnknown* unknown = nullptr;
    ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
    ITfFnReconversion* function = nullptr;
    ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
              S_OK);
    unknown->Release();
    ITfCandidateList* list = nullptr;
    ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
    ASSERT_NE(list, nullptr);
    list->Release();
    function->Release();
    context.refuse_sync = true;
    service.deliver_reconversion_result_for_test(std::move(candidates), "あした");
    context.RunDeferred();
    ASSERT_TRUE(service.has_reconversion_ui_for_test());
    ASSERT_EQ(service.candidate_selected_for_test(), 0);
    ASSERT_TRUE(context.deferred.empty());
  }
  // Clicks row `idx` and expects the choice to wait for the application.
  void ClickQueued(int idx) {
    const size_t requests_before = context.flags_seen.size();
    service.click_candidate_for_test(idx);
    ASSERT_EQ(context.flags_seen.size(), requests_before + 1);
    EXPECT_EQ(context.flags_seen.back(), static_cast<DWORD>(TF_ES_ASYNCDONTCARE | TF_ES_READWRITE));
    ASSERT_EQ(context.deferred.size(), 1u) << "the click must queue its replacement";
    ASSERT_TRUE(service.reconversion_select_pending_for_test());
    EXPECT_EQ(*text, L"明日別");
    EXPECT_TRUE(service.has_reconversion_ui_for_test());
  }

  TestContext context;
  std::shared_ptr<std::wstring> text;
  TestRange range;
  TestRange moved;
  azookey::tsf::TextService service;
};

TEST(ReconversionFunctionTest, ClickInWordReplacesFromQueuedSession) {
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open());
  ASSERT_NO_FATAL_FAILURE(test.ClickQueued(1));
  // Enter would choose what the window highlights.
  EXPECT_EQ(test.service.candidate_selected_for_test(), 1);

  const size_t requests_before_run = test.context.flags_seen.size();
  test.context.RunDeferred();
  EXPECT_EQ(*test.text, L"明晩別");
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  EXPECT_FALSE(test.service.reconversion_select_pending_for_test());
  // No nested lock is requested from inside the session (Word would refuse it).
  EXPECT_EQ(test.context.flags_seen.size(), requests_before_run);
  const auto corrections = test.service.queued_corrections_for_test();
  ASSERT_EQ(corrections.size(), 1u);
  EXPECT_EQ(corrections[0].kind, "reconvert");
  EXPECT_EQ(corrections[0].rejected_surface, "明日");
  ASSERT_TRUE(corrections[0].selected_surface.has_value());
  EXPECT_EQ(*corrections[0].selected_surface, "明晩");
}

TEST(ReconversionFunctionTest, QueuedChoiceIgnoresEnterAndAnotherClick) {
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open());
  ASSERT_NO_FATAL_FAILURE(test.ClickQueued(1));

  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_RETURN, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  test.service.click_candidate_for_test(0);
  EXPECT_EQ(test.context.deferred.size(), 1u);
  EXPECT_EQ(test.service.candidate_selected_for_test(), 1);
  EXPECT_TRUE(test.service.has_reconversion_ui_for_test());

  test.context.RunDeferred();
  EXPECT_EQ(*test.text, L"明晩別");
  EXPECT_EQ(test.range.set_text_calls(), 1);
  EXPECT_EQ(test.service.queued_corrections_for_test().size(), 1u);
}

TEST(ReconversionFunctionTest, QueuedChoiceLeavesTextAfterSelectionChangeOrEscape) {
  for (const bool escape : {false, true}) {
    SCOPED_TRACE(escape ? "escape" : "selection change");
    WordReconversionChoice test;
    ASSERT_NO_FATAL_FAILURE(test.Open());
    ASSERT_NO_FATAL_FAILURE(test.ClickQueued(1));
    if (escape) {
      KeyboardStateGuard keyboard_state;
      BOOL eaten = FALSE;
      ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_ESCAPE, 0, &eaten), S_OK);
      EXPECT_TRUE(eaten);
    } else {
      test.context.selection = &test.moved;
      ChangedSelectionRecord record;
      ASSERT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
    }
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());

    test.context.RunDeferred();
    EXPECT_EQ(*test.text, L"明日別");
    EXPECT_EQ(test.range.set_text_calls(), 0);
    EXPECT_TRUE(test.service.queued_corrections_for_test().empty());
  }
}

// tsf-deep-integration-spec §2.3: an app that draws the list moves the
// highlight with SetSelection as ↑↓ do, replaces the range with it on Finalize
// as Enter does, and closes the list on Abort as Esc does.
TEST(ReconversionFunctionTest, AppBehaviorSelectsReplacesAndAbortsTheList) {
  {
    SCOPED_TRACE("SetSelection and Finalize");
    WordReconversionChoice test;
    ASSERT_NO_FATAL_FAILURE(test.Open());
    const auto behavior = test.service.candidate_list_behavior_for_test();
    ASSERT_TRUE(behavior);
    EXPECT_EQ(behavior->SetSelection(1), S_OK);
    EXPECT_EQ(test.service.candidate_selected_for_test(), 1);
    EXPECT_TRUE(test.context.deferred.empty());
    EXPECT_EQ(*test.text, L"明日別");
    EXPECT_EQ(behavior->Finalize(), S_OK);
    ASSERT_EQ(test.context.deferred.size(), 1u);
    EXPECT_TRUE(test.service.reconversion_select_pending_for_test());
    test.context.RunDeferred();
    EXPECT_EQ(*test.text, L"明晩別");
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_EQ(test.service.queued_corrections_for_test().size(), 1u);
  }
  {
    SCOPED_TRACE("Abort");
    WordReconversionChoice test;
    ASSERT_NO_FATAL_FAILURE(test.Open());
    const auto behavior = test.service.candidate_list_behavior_for_test();
    ASSERT_TRUE(behavior);
    EXPECT_EQ(behavior->Abort(), S_OK);
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_FALSE(test.service.candidate_window_showing_for_test());
    EXPECT_TRUE(test.context.deferred.empty());
    EXPECT_EQ(*test.text, L"明日別");
    EXPECT_EQ(behavior->Finalize(), E_FAIL);
  }
}

TEST(ReconversionFunctionTest, FailedChoiceReturnsHighlightAndKeepsCandidates) {
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open());
  ASSERT_NO_FATAL_FAILURE(test.ClickQueued(1));
  // The application changed the range before it granted the lock.
  (*test.text)[1] = L'晩';
  test.context.RunDeferred();
  EXPECT_EQ(*test.text, L"明晩別");
  EXPECT_EQ(test.range.set_text_calls(), 0);
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_FALSE(test.service.reconversion_select_pending_for_test());
  EXPECT_EQ(test.service.candidate_selected_for_test(), 0);
  EXPECT_TRUE(test.service.queued_corrections_for_test().empty());

  // Enter now chooses the highlighted candidate; a key event gets the lock.
  (*test.text)[1] = L'日';
  test.context.refuse_sync = false;
  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_RETURN, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  EXPECT_EQ(*test.text, L"あした別");
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
}

// M68 (legacy-parity-spec §1.4「候補のページ」): the reconversion list turns
// pages with PageUp / PageDown, and a digit picks on the current page.
std::vector<std::wstring> NumberedReconversionCandidates() {
  std::vector<std::wstring> candidates;
  for (int i = 0; i < 20; ++i) candidates.push_back(L"候補" + std::to_wstring(i));
  return candidates;
}

TEST(ReconversionFunctionTest, PageKeysAndDigitsGoByTheCurrentPage) {
  // 20 candidates: pages [0, 9), [9, 18), [18, 20).
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open(NumberedReconversionCandidates()));
  test.context.refuse_sync = false;
  KeyboardStateGuard keyboard_state;
  const auto press = [&](WPARAM key) {
    BOOL tested = FALSE;
    EXPECT_EQ(test.service.OnTestKeyDown(&test.context, key, 0, &tested), S_OK);
    EXPECT_TRUE(tested) << key;
    BOOL eaten = FALSE;
    EXPECT_EQ(test.service.OnKeyDown(&test.context, key, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten) << key;
  };

  press(VK_NEXT);
  EXPECT_EQ(test.service.candidate_selected_for_test(), 9);
  press(VK_NEXT);
  EXPECT_EQ(test.service.candidate_selected_for_test(), 18);
  // The last page holds two: 3 does nothing and keeps the list.
  press('3');
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(*test.text, L"明日別");
  press(VK_NEXT);
  EXPECT_EQ(test.service.candidate_selected_for_test(), 0);
  press(VK_PRIOR);
  EXPECT_EQ(test.service.candidate_selected_for_test(), 18);
  press(VK_PRIOR);
  EXPECT_EQ(test.service.candidate_selected_for_test(), 9);
  // The numpad digits are candidate numbers too.
  press(VK_NUMPAD3);
  EXPECT_EQ(*test.text, L"候補11別");
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
}

TEST(ReconversionFunctionTest, ShiftedDigitIsNoCandidateNumber) {
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open(NumberedReconversionCandidates()));
  KeyboardStateGuard keyboard_state;
  keyboard_state.SetDown(VK_SHIFT, true);
  // The key is not the list's: the list closes and the range is left alone, as
  // for any other key (tsf-deep-integration-spec §3.5, legacy-parity-spec §1.4).
  BOOL tested = FALSE;
  EXPECT_EQ(test.service.OnTestKeyDown(&test.context, '3', 0, &tested), S_OK);
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(*test.text, L"明日別");
  keyboard_state.SetDown(VK_SHIFT, false);
}

TEST(ReconversionFunctionTest, ClickWhereTheLockIsGrantedReplacesAtOnce) {
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open());
  // Notepad grants the lock even outside its own calls.
  test.context.refuse_sync = false;
  const size_t requests_before = test.context.flags_seen.size();
  test.service.click_candidate_for_test(1);
  // The replacement is the only request: the correction's privacy check reads
  // with the session's cookie instead of asking for a nested lock.
  ASSERT_EQ(test.context.flags_seen.size(), requests_before + 1);
  EXPECT_EQ(test.context.flags_seen.back(),
            static_cast<DWORD>(TF_ES_ASYNCDONTCARE | TF_ES_READWRITE));
  EXPECT_TRUE(test.context.deferred.empty());
  EXPECT_EQ(*test.text, L"明晩別");
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  EXPECT_FALSE(test.service.reconversion_select_pending_for_test());
  EXPECT_EQ(test.service.queued_corrections_for_test().size(), 1u);
}

TEST(ReconversionFunctionTest, MovingSelectionDismissesDisplayedReconversion) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日別");
  TestRange original(&context, text, 0, 2);
  TestRange moved(&context, text, 3, 3);
  auto* function = new azookey::tsf::ReconversionFunction(
      1, [](ITfRange*, const std::wstring&, std::vector<std::wstring>& candidates) {
        candidates.push_back(L"あした");
        return S_OK;
      });
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&original, &list), S_OK);
  function->Release();
  ASSERT_NE(list, nullptr);

  azookey::tsf::TextService service;
  service.set_reconversion_ui_for_test(&context, &original, list);
  list->Release();
  context.selection = &moved;
  ChangedSelectionRecord record;
  EXPECT_EQ(service.OnEndEdit(&context, 1, &record), S_OK);
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  BOOL eaten = TRUE;
  EXPECT_EQ(service.OnTestKeyDown(&context, VK_RETURN, 0, &eaten), S_OK);
  EXPECT_FALSE(eaten);
  EXPECT_EQ(*text, L"明日別");
  service.Deactivate();
}

TEST(ReconversionFunctionTest, RightClickCacheMissReturnsOriginalThenShowsDelayedHostCandidates) {
  using namespace azookey::ipc;
  char* prior_token = nullptr;
  size_t token_length = 0;
  ASSERT_EQ(_dupenv_s(&prior_token, &token_length, "AZOOKEY_IPC_HANDSHAKE_TOKEN"), 0);
  const std::string original_token = prior_token ? prior_token : "";
  std::free(prior_token);
  struct TokenRestore {
    std::string value;
    ~TokenRestore() { _putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", value.c_str()); }
  } restore{original_token};
  ASSERT_EQ(_putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", "reconversion-test-token"), 0);

  const std::string pipe_name =
      "\\\\.\\pipe\\azookey-reconversion-wire-" + std::to_string(GetCurrentProcessId());
  std::atomic<int> reverse_count{0};
  std::atomic<int> query_count{0};
  HostReplyGate query_gate;
  NamedPipeServer server;
  ASSERT_TRUE(server.Start(pipe_name, [&](const Envelope& request) -> std::optional<Envelope> {
    Envelope response = request;
    if (request.type == MessageType::Handshake) {
      HandshakeResponse payload;
      payload.host_version = "test-host";
      payload.accepted = true;
      response.payload_json = BuildHandshakeResponse(payload);
      return response;
    }
    if (request.type == MessageType::ReverseConvert) {
      const auto payload = ParseReverseConvertRequest(request.payload_json);
      if (payload && payload->surface == "明日") ++reverse_count;
      response.payload_json = BuildReverseConvertResponse({"あした", 1.0});
      return response;
    }
    if (request.type == MessageType::QueryCandidates) {
      const auto payload = ParseQueryCandidatesRequest(request.payload_json);
      if (payload && payload->reading == "あした" && !payload->secure && payload->live)
        ++query_count;
      query_gate.BlockUntilReleased();
      QueryCandidatesResponse result;
      result.candidates.push_back({"明日", "あした", 1.0, "test"});
      result.candidates.push_back({"あした", "あした", 0.9, "test"});
      response.payload_json = BuildQueryCandidatesResponse(result);
      return response;
    }
    return std::nullopt;
  }));

  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  ReleaseHostReplyOnExit release_on_exit{query_gate};
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_text_edit_context_for_test(&context);
  service.set_ipc_pipe_name_for_test(pipe_name);
  service.start_ipc_worker_for_test();
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  ASSERT_TRUE(query_gate.WaitForArrival());
  EXPECT_EQ(reverse_count.load(), 1);
  EXPECT_EQ(query_count.load(), 1);
  ULONG count = 0;
  ASSERT_EQ(list->GetCandidateNum(&count), S_OK);
  EXPECT_EQ(count, 1u);
  ITfCandidateString* original = nullptr;
  ASSERT_EQ(list->GetCandidate(0, &original), S_OK);
  BSTR original_value = nullptr;
  ASSERT_EQ(original->GetString(&original_value), S_OK);
  EXPECT_STREQ(original_value, L"明日");
  SysFreeString(original_value);
  original->Release();
  EXPECT_EQ(list->SetResult(0, CAND_FINALIZED), S_OK);
  EXPECT_EQ(*text, L"明日");
  EXPECT_EQ(range.set_text_calls(), 0);
  list->Release();

  query_gate.Release();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline && !service.has_reconversion_result_for_test())
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(service.has_reconversion_result_for_test());
  service.process_reconversion_result_for_test();
  ASSERT_TRUE(service.has_reconversion_ui_for_test());
  // The open azooKey UI owns the Host candidates; the application still sees the original.
  list = nullptr;
  ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
  ASSERT_NE(list, nullptr);
  ASSERT_EQ(list->GetCandidateNum(&count), S_OK);
  EXPECT_EQ(count, 1u);
  list->Release();
  ASSERT_TRUE(service.has_reconversion_ui_for_test());
  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(&context, VK_DOWN, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(&context, VK_RETURN, 0, &eaten), S_OK);
  EXPECT_TRUE(eaten);
  EXPECT_EQ(*text, L"あした");
  EXPECT_EQ(range.set_text_calls(), 1);
  function->Release();
  service.stop_ipc_worker_for_test();
  service.Deactivate();
  server.Stop();
}

// DEV-1486: a Host without a reading for the surface must not leave the convert
// key armed with an open range; the next press asks the Host again.
TEST(ReconversionFunctionTest, ConvertKeyWithUnknownReadingReleasesRangeAndRetries) {
  using namespace azookey::ipc;
  char* prior_token = nullptr;
  size_t token_length = 0;
  ASSERT_EQ(_dupenv_s(&prior_token, &token_length, "AZOOKEY_IPC_HANDSHAKE_TOKEN"), 0);
  const std::string original_token = prior_token ? prior_token : "";
  std::free(prior_token);
  struct TokenRestore {
    std::string value;
    ~TokenRestore() { _putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", value.c_str()); }
  } restore{original_token};
  ASSERT_EQ(_putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", "reconversion-test-token"), 0);

  const std::string pipe_name =
      "\\\\.\\pipe\\azookey-reconversion-no-reading-" + std::to_string(GetCurrentProcessId());
  std::atomic<int> reverse_count{0};
  std::atomic<int> query_count{0};
  NamedPipeServer server;
  ASSERT_TRUE(server.Start(pipe_name, [&](const Envelope& request) -> std::optional<Envelope> {
    Envelope response = request;
    if (request.type == MessageType::Handshake) {
      HandshakeResponse payload;
      payload.host_version = "test-host";
      payload.accepted = true;
      response.payload_json = BuildHandshakeResponse(payload);
      return response;
    }
    if (request.type == MessageType::ReverseConvert) {
      ++reverse_count;
      response.payload_json = BuildReverseConvertResponse({});
      return response;
    }
    if (request.type == MessageType::QueryCandidates) {
      ++query_count;
      response.payload_json = BuildQueryCandidatesResponse({});
      return response;
    }
    return std::nullopt;
  }));

  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_text_edit_context_for_test(&context);
  service.set_ipc_pipe_name_for_test(pipe_name);
  service.start_ipc_worker_for_test();
  KeyboardStateGuard keyboard_state;
  const auto press_convert_and_wait = [&] {
    BOOL eaten = FALSE;
    ASSERT_EQ(service.OnKeyDown(&context, VK_CONVERT, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline &&
           !service.has_reconversion_result_for_test())
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_TRUE(service.has_reconversion_result_for_test());
    service.process_reconversion_result_for_test();
  };

  press_convert_and_wait();
  EXPECT_EQ(reverse_count.load(), 1);
  EXPECT_EQ(query_count.load(), 0);
  EXPECT_FALSE(service.has_reconversion_ui_for_test());

  press_convert_and_wait();
  EXPECT_EQ(reverse_count.load(), 2);
  EXPECT_EQ(query_count.load(), 0);
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  EXPECT_EQ(*text, L"明日");
  EXPECT_EQ(range.set_text_calls(), 0);
  service.stop_ipc_worker_for_test();
  service.Deactivate();
  server.Stop();
}

void VerifyEmptyPrefetchCanRetry(bool use_convert_key, bool consume_empty_result) {
  using namespace azookey::ipc;
  char* prior_token = nullptr;
  size_t token_length = 0;
  ASSERT_EQ(_dupenv_s(&prior_token, &token_length, "AZOOKEY_IPC_HANDSHAKE_TOKEN"), 0);
  const std::string original_token = prior_token ? prior_token : "";
  std::free(prior_token);
  struct TokenRestore {
    std::string value;
    ~TokenRestore() { _putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", value.c_str()); }
  } restore{original_token};
  ASSERT_EQ(_putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", "reconversion-test-token"), 0);

  const std::string pipe_name = "\\\\.\\pipe\\azookey-reconversion-empty-prefetch-" +
                                std::to_string(GetCurrentProcessId()) +
                                (use_convert_key ? "-convert" : "-right-click") +
                                (consume_empty_result ? "-consumed" : "-pending");
  std::atomic<int> reverse_count{0};
  std::atomic<int> query_count{0};
  HostReplyGate recovered_query_gate;
  NamedPipeServer server;
  ASSERT_TRUE(server.Start(pipe_name, [&](const Envelope& request) -> std::optional<Envelope> {
    Envelope response = request;
    if (request.type == MessageType::Handshake) {
      HandshakeResponse payload;
      payload.host_version = "test-host";
      payload.accepted = true;
      response.payload_json = BuildHandshakeResponse(payload);
      return response;
    }
    if (request.type == MessageType::ReverseConvert) {
      ++reverse_count;
      response.payload_json = BuildReverseConvertResponse({"あした", 1.0});
      return response;
    }
    if (request.type == MessageType::QueryCandidates) {
      const int attempt = ++query_count;
      if (attempt == 2) recovered_query_gate.BlockUntilReleased();
      QueryCandidatesResponse result;
      if (attempt == 2) result.candidates.push_back({"あした", "あした", 1.0, "test"});
      response.payload_json = BuildQueryCandidatesResponse(result);
      return response;
    }
    return std::nullopt;
  }));

  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  ReleaseHostReplyOnExit release_on_exit{recovered_query_gate};
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_text_edit_context_for_test(&context);
  service.set_ipc_pipe_name_for_test(pipe_name);
  service.start_ipc_worker_for_test();
  ChangedSelectionRecord record;
  ASSERT_EQ(service.OnEndEdit(&context, 1, &record), S_OK);
  service.process_candidates_ready_for_test();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline && !service.has_reconversion_result_for_test())
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(service.has_reconversion_result_for_test());
  ASSERT_EQ(query_count.load(), 1);
  if (consume_empty_result) {
    service.process_reconversion_result_for_test();
    EXPECT_FALSE(service.has_reconversion_result_for_test());
  }

  if (use_convert_key) {
    KeyboardStateGuard keyboard_state;
    BOOL eaten = FALSE;
    ASSERT_EQ(service.OnKeyDown(&context, VK_CONVERT, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);
  } else {
    IUnknown* unknown = nullptr;
    ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
    ITfFnReconversion* function = nullptr;
    ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
              S_OK);
    unknown->Release();
    ITfCandidateList* list = nullptr;
    ASSERT_EQ(function->GetReconversion(&range, &list), S_OK);
    ASSERT_NE(list, nullptr);
    ULONG count = 0;
    EXPECT_EQ(list->GetCandidateNum(&count), S_OK);
    EXPECT_EQ(count, 1u);
    list->Release();
    function->Release();
  }
  ASSERT_TRUE(recovered_query_gate.WaitForArrival());
  EXPECT_EQ(reverse_count.load(), 2);
  EXPECT_EQ(query_count.load(), 2);
  if (!consume_empty_result) service.process_reconversion_result_for_test();
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  recovered_query_gate.Release();
  const auto recovery_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < recovery_deadline &&
         !service.has_reconversion_result_for_test())
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(service.has_reconversion_result_for_test());
  service.process_reconversion_result_for_test();
  EXPECT_TRUE(service.has_reconversion_ui_for_test());
  EXPECT_EQ(*text, L"明日");
  EXPECT_EQ(range.set_text_calls(), 0);
  service.stop_ipc_worker_for_test();
  service.Deactivate();
  server.Stop();
}

TEST(ReconversionFunctionTest, EmptyPrefetchBeforeResultDeliveryRetriesRightClickAndConvert) {
  VerifyEmptyPrefetchCanRetry(false, false);
  VerifyEmptyPrefetchCanRetry(true, false);
}

TEST(ReconversionFunctionTest, EmptyPrefetchAfterResultDeliveryRetriesRightClickAndConvert) {
  VerifyEmptyPrefetchCanRetry(false, true);
  VerifyEmptyPrefetchCanRetry(true, true);
}

TEST(ReconversionFunctionTest, SelectionAndContextChangesInvalidateDelayedHostCandidates) {
  using namespace azookey::ipc;
  char* prior_token = nullptr;
  size_t token_length = 0;
  ASSERT_EQ(_dupenv_s(&prior_token, &token_length, "AZOOKEY_IPC_HANDSHAKE_TOKEN"), 0);
  const std::string original_token = prior_token ? prior_token : "";
  std::free(prior_token);
  struct TokenRestore {
    std::string value;
    ~TokenRestore() { _putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", value.c_str()); }
  } restore{original_token};
  ASSERT_EQ(_putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", "reconversion-test-token"), 0);

  const std::string pipe_name =
      "\\\\.\\pipe\\azookey-reconversion-stale-" + std::to_string(GetCurrentProcessId());
  HostReplyGate query_gate;
  HostReplyGate second_reverse_gate;
  std::atomic<int> reverse_count{0};
  std::atomic<int> query_count{0};
  NamedPipeServer server;
  ASSERT_TRUE(server.Start(pipe_name, [&](const Envelope& request) -> std::optional<Envelope> {
    Envelope response = request;
    if (request.type == MessageType::Handshake) {
      HandshakeResponse payload;
      payload.host_version = "test-host";
      payload.accepted = true;
      response.payload_json = BuildHandshakeResponse(payload);
      return response;
    }
    if (request.type == MessageType::ReverseConvert) {
      if (++reverse_count == 2) second_reverse_gate.BlockUntilReleased();
      response.payload_json = BuildReverseConvertResponse({"あした", 1.0});
      return response;
    }
    if (request.type == MessageType::QueryCandidates) {
      ++query_count;
      query_gate.BlockUntilReleased();
      QueryCandidatesResponse result;
      result.candidates.push_back({"あした", "あした", 1.0, "test"});
      response.payload_json = BuildQueryCandidatesResponse(result);
      return response;
    }
    return std::nullopt;
  }));

  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日別");
  TestRange original(&context, text, 0, 2);
  TestRange moved(&context, text, 3, 3);
  context.selection = &original;
  azookey::tsf::TextService service;
  ReleaseHostReplyOnExit release_query_on_exit{query_gate};
  ReleaseHostReplyOnExit release_reverse_on_exit{second_reverse_gate};
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_text_edit_context_for_test(&context);
  service.set_ipc_pipe_name_for_test(pipe_name);
  service.start_ipc_worker_for_test();
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(&original, &list), S_OK);
  ASSERT_NE(list, nullptr);
  list->Release();
  ASSERT_TRUE(query_gate.WaitForArrival());
  context.selection = &moved;
  ChangedSelectionRecord record;
  ASSERT_EQ(service.OnEndEdit(&context, 1, &record), S_OK);
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  query_gate.Release();
  // The next request can only complete after the blocked response was consumed.
  context.selection = &original;
  ASSERT_EQ(function->GetReconversion(&original, &list), S_OK);
  list->Release();
  ASSERT_TRUE(second_reverse_gate.WaitForArrival());
  EXPECT_EQ(query_count.load(), 1);
  EXPECT_FALSE(service.has_reconversion_result_for_test());
  service.process_reconversion_result_for_test();
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  second_reverse_gate.Release();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline && !service.has_reconversion_result_for_test())
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(service.has_reconversion_result_for_test());
  EXPECT_EQ(query_count.load(), 2);
  ASSERT_EQ(service.OnPopContext(&context), S_OK);
  service.process_reconversion_result_for_test();
  EXPECT_FALSE(service.has_reconversion_ui_for_test());
  EXPECT_EQ(*text, L"明日別");
  function->Release();
  service.stop_ipc_worker_for_test();
  service.Deactivate();
  server.Stop();
}

// DEV-1529 / user-learning-enhancement-spec §4.1: choosing another candidate
// in the azooKey reconversion UI sends CommitCorrection "reconvert"; keeping
// the original sends nothing.
TEST(ReconversionFunctionTest, ChoosingAnotherCandidateSendsReconvertCorrection) {
  for (const bool choose_other : {true, false}) {
    SCOPED_TRACE(choose_other ? "other candidate" : "original kept");
    TestContext context;
    auto text = std::make_shared<std::wstring>(L"明日");
    TestRange range(&context, text, 0, 2);
    context.selection = &range;
    azookey::tsf::TextService service;
    service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
    service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal"}})");
    service.set_commit_correction_supported_for_test(true);
    service.set_text_edit_context_for_test(&context);
    service.set_reconversion_cache_for_test(&context, L"明日", {L"明日", L"あした"}, "あした");
    IUnknown* unknown = nullptr;
    ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
    ITfFnReconversion* function = nullptr;
    ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
              S_OK);
    unknown->Release();
    EXPECT_EQ(function->Reconvert(&range), S_OK);
    ASSERT_TRUE(service.has_reconversion_ui_for_test());

    KeyboardStateGuard keyboard_state;
    BOOL eaten = FALSE;
    if (choose_other) {
      ASSERT_EQ(service.OnKeyDown(&context, VK_DOWN, 0, &eaten), S_OK);
      EXPECT_TRUE(eaten);
    }
    eaten = FALSE;
    ASSERT_EQ(service.OnKeyDown(&context, VK_RETURN, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);

    const auto corrections = service.queued_corrections_for_test();
    if (choose_other) {
      EXPECT_EQ(*text, L"あした");
      ASSERT_EQ(corrections.size(), 1u);
      EXPECT_EQ(corrections[0].kind, "reconvert");
      EXPECT_EQ(corrections[0].reading, "あした");
      EXPECT_EQ(corrections[0].rejected_surface, "明日");
      ASSERT_TRUE(corrections[0].selected_surface.has_value());
      EXPECT_EQ(*corrections[0].selected_surface, "あした");
      EXPECT_FALSE(corrections[0].observation_id.empty());
      EXPECT_FALSE(corrections[0].target_observation_id);
    } else {
      EXPECT_EQ(*text, L"明日");
      EXPECT_TRUE(corrections.empty());
    }
    function->Release();
    service.Deactivate();
  }
}

TEST(ReconversionFunctionTest, ReconvertInAContextThatTurnedSecureSendsNoCorrection) {
  TestContext context;
  auto text = std::make_shared<std::wstring>(L"明日");
  TestRange range(&context, text, 0, 2);
  context.selection = &range;
  azookey::tsf::TextService service;
  service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
  service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal"}})");
  service.set_commit_correction_supported_for_test(true);
  service.set_text_edit_context_for_test(&context);
  service.set_reconversion_cache_for_test(&context, L"明日", {L"明日", L"あした"}, "あした");
  IUnknown* unknown = nullptr;
  ASSERT_EQ(service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  EXPECT_EQ(function->Reconvert(&range), S_OK);
  ASSERT_TRUE(service.has_reconversion_ui_for_test());

  service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(&context, VK_DOWN, 0, &eaten), S_OK);
  eaten = FALSE;
  ASSERT_EQ(service.OnKeyDown(&context, VK_RETURN, 0, &eaten), S_OK);
  EXPECT_TRUE(service.queued_corrections_for_test().empty());
  function->Release();
  service.Deactivate();
}

// Only its identity matters: a focus change away from it.
class TestDocumentMgr final : public ITfDocumentMgr {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfDocumentMgr) return E_NOINTERFACE;
    *out = static_cast<ITfDocumentMgr*>(this);
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 1; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP CreateContext(TfClientId, DWORD, IUnknown*, ITfContext**, TfEditCookie*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP Push(ITfContext*) override { return E_NOTIMPL; }
  STDMETHODIMP Pop(DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP GetTop(ITfContext**) override { return E_NOTIMPL; }
  STDMETHODIMP GetBase(ITfContext**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumContexts(IEnumTfContexts**) override { return E_NOTIMPL; }
};

// proofread-view-spec §2: a select from the batch correction view places the selection and,
// once the select session has returned, opens reconversion for that range.
class ProofreadReconversion {
 public:
  explicit ProofreadReconversion(std::wstring document = L"今日は明日の天気")
      : text(std::make_shared<std::wstring>(std::move(document))),
        window(&context, text, 0, text->size()) {
    context.selectable = true;
    context.composable = true;
    service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
    service.set_text_edit_context_for_test(&context);
    service.begin_proofread_session_for_test(&context, &window, *text);
  }
  ~ProofreadReconversion() {
    service.preedit_kana_.clear();
    service.Deactivate();
  }
  // The page's caret is where the user left it, and only a composition shows
  // the range the TIP selects.
  void RunInChromium(size_t page_caret = 0) {
    chromium.emplace();
    ASSERT_NE(chromium->hwnd, nullptr);
    view.window = chromium->hwnd;
    context.view = &view;
    context.page_caret = page_caret;
  }
  // Selects 明日 and opens its candidates.
  void OpenCandidates() {
    service.set_reconversion_cache_for_test(&context, L"明日", {L"あした", L"明晩"});
    ASSERT_EQ(Select(), azookey::ipc::proofread::SelectResult::Ok);
    service.run_pending_proofread_reconversion_for_test();
    ASSERT_TRUE(service.has_reconversion_ui_for_test());
  }
  BOOL TestKey(WPARAM key) {
    BOOL eaten = FALSE;
    EXPECT_EQ(service.OnTestKeyDown(&context, key, 0, &eaten), S_OK);
    return eaten;
  }
  BOOL Key(WPARAM key) {
    BOOL eaten = FALSE;
    EXPECT_EQ(service.OnKeyDown(&context, key, 0, &eaten), S_OK);
    return eaten;
  }
  std::optional<azookey::ipc::proofread::SelectResult> Select(bool reconvert = true) {
    return Select({kTomorrow.start, kTomorrow.length, reconvert});
  }
  std::optional<azookey::ipc::proofread::SelectResult> Select(
      azookey::ipc::proofread::SelectRequest request) {
    service.apply_proofread_selection_for_test(request);
    return service.last_proofread_select_result_for_test();
  }

  // Whether both key callbacks kept the key from the application.
  bool PressNonConvert(TestContext* target = nullptr) {
    if (!target) target = &context;
    KeyboardStateGuard keyboard_state;
    BOOL tested = FALSE;
    BOOL eaten = FALSE;
    EXPECT_EQ(service.OnTestKeyDown(target, VK_NONCONVERT, 0, &tested), S_OK);
    EXPECT_EQ(service.OnKeyDown(target, VK_NONCONVERT, 0, &eaten), S_OK);
    return tested && eaten;
  }
  // M16: selects, then opens the prompt window on that selection and submits.
  // `chosen`, if any, is what the user selects after the TIP's select.
  void OpenPrompt(azookey::ipc::proofread::SelectRequest request, ITfRange* chosen = nullptr) {
    AllowPrompt();
    ASSERT_TRUE(service.create_candidate_window_for_test());
    ASSERT_EQ(Select(std::move(request)), azookey::ipc::proofread::SelectResult::Ok);
    if (chosen) context.selection = chosen;
    DoubleTapAlnum();
    ASSERT_TRUE(service.magic_conversion_open_for_test());
    service.submit_magic_conversion_for_test(L"英語に翻訳");
  }
  void AllowPrompt() {
    service.set_privacy_settings_for_test(
        R"({"privacy":{"mode":"normal","externalAiConsent":true}})");
    service.set_magic_conversion_for_test(true, "openai");
    service.set_host_transform_capability_for_test(true);
    service.set_prompt_dialog_headless_for_test(true);
  }
  void DoubleTapAlnum() {
    KeyboardStateGuard keyboard_state;
    for (const uint64_t at_ms : {20000, 20200}) {
      service.set_double_tap_now_for_test(at_ms);
      BOOL eaten = FALSE;
      ASSERT_EQ(service.OnKeyDown(&context, VK_OEM_ATTN, 0, &eaten), S_OK);
      ASSERT_TRUE(eaten);
    }
    service.process_candidates_ready_for_test();
  }

  static inline const azookey::ipc::proofread::SelectRequest kToday{0, 2, true, {}};
  static inline const azookey::ipc::proofread::SelectRequest kTomorrow{3, 2, true, {}};
  std::optional<ChromiumWindow> chromium;
  TestView view;
  TestContext context;
  std::shared_ptr<std::wstring> text;
  TestRange window;
  azookey::tsf::TextService service;
};

using azookey::ipc::proofread::SelectResult;

TEST(ProofreadReconversionTest, PlacedSelectionAsksTheHostAfterTheSelectSessionReturns) {
  ProofreadReconversion test;
  EXPECT_EQ(test.Select(), SelectResult::Ok);
  ASSERT_NE(test.context.placed, nullptr);
  // Nothing starts inside the select session.
  EXPECT_TRUE(test.service.has_pending_proofread_reconversion_for_test());
  EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
  EXPECT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

TEST(ProofreadReconversionTest, PlacedSelectionOpensCachedCandidates) {
  ProofreadReconversion test;
  test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明日"});
  EXPECT_EQ(test.Select(), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

TEST(ProofreadReconversionTest, SelectWithoutReconvertOnlySelects) {
  ProofreadReconversion test;
  EXPECT_EQ(test.Select(false), SelectResult::Ok);
  EXPECT_NE(test.context.placed, nullptr);
  EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
}

TEST(ProofreadReconversionTest, ChangedDocumentOpensNoCandidates) {
  {
    ProofreadReconversion test;
    (*test.text)[3] = L'昨';
    EXPECT_EQ(test.Select(), SelectResult::DocumentChanged);
    EXPECT_EQ(test.context.placed, nullptr);
    EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
  }
  {
    // The text under the selection changes before the candidates open.
    ProofreadReconversion test;
    EXPECT_EQ(test.Select(), SelectResult::Ok);
    (*test.text)[3] = L'昨';
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  }
}

TEST(ProofreadReconversionTest, SecureContextGetsTheSelectionOnly) {
  {
    ProofreadReconversion test;
    test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
    EXPECT_EQ(test.Select(), SelectResult::Ok);
    EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
  }
  {
    // The context turns secure before the candidates open.
    ProofreadReconversion test;
    test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした"});
    EXPECT_EQ(test.Select(), SelectResult::Ok);
    test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  }
}

TEST(ProofreadReconversionTest, ReadingInProgressOpensNoCandidates) {
  {
    ProofreadReconversion test;
    test.service.preedit_kana_ = "あ";
    EXPECT_EQ(test.Select(), SelectResult::Failed);
    EXPECT_EQ(test.context.placed, nullptr);
    EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
  }
  {
    // A reading starts before the candidates open.
    ProofreadReconversion test;
    EXPECT_EQ(test.Select(), SelectResult::Ok);
    test.service.preedit_kana_ = "あ";
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
  }
}

TEST(ProofreadReconversionTest, EndedSessionDropsPendingCandidates) {
  ProofreadReconversion test;
  EXPECT_EQ(test.Select(), SelectResult::Ok);
  ASSERT_TRUE(test.service.has_pending_proofread_reconversion_for_test());
  test.service.end_proofread_session_for_test();
  EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
}

TEST(ProofreadReconversionTest, NewerSelectReplacesQueuedCandidates) {
  {
    ProofreadReconversion test;
    EXPECT_EQ(test.Select(ProofreadReconversion::kToday), SelectResult::Ok);
    EXPECT_EQ(test.Select(), SelectResult::Ok);
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
  }
  {
    // A refused select still drops the earlier one's candidates.
    ProofreadReconversion test;
    EXPECT_EQ(test.Select(ProofreadReconversion::kToday), SelectResult::Ok);
    EXPECT_EQ(test.Select({7, 5, true}), SelectResult::InvalidRange);
    EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
  }
  {
    ProofreadReconversion test;
    EXPECT_EQ(test.Select(ProofreadReconversion::kToday), SelectResult::Ok);
    (*test.text)[6] = L'元';
    EXPECT_EQ(test.Select(), SelectResult::DocumentChanged);
    EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
  }
}

TEST(ProofreadReconversionTest, UnfocusedContextOpensNoCandidates) {
  ProofreadReconversion test;
  EXPECT_EQ(test.Select(), SelectResult::Ok);
  test.service.set_text_edit_context_for_test(nullptr);
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
  EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
}

// DEV-1583: a finding's suggestions join the candidates as text and are never learned.
std::optional<SelectResult> SelectWithSuggestions(ProofreadReconversion& test,
                                                  std::vector<std::string> suggestions) {
  return test.Select({3, 2, true, std::move(suggestions)});
}

TEST(ProofreadReconversionTest, SuggestionsFollowTheHostsFirstCandidate) {
  ProofreadReconversion test;
  test.service.set_reconversion_cache_for_test(&test.context, L"明日",
                                               {L"あした", L"明日", L"明晩"}, "あした");
  // Like the original or a Host candidate, or twice: dropped, the Host's keeps its place.
  EXPECT_EQ(SelectWithSuggestions(test, {"明晩", "明日", "翌日", "翌日", "あす"}),
            SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"翌日", L"あす", L"明日", L"明晩"}));
}

TEST(ProofreadReconversionTest, HostAnswerKeepsTheSuggestionOrder) {
  // No cache: the Host is asked, and its answer is merged the same way.
  ProofreadReconversion test;
  EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
  test.service.deliver_reconversion_result_for_test({L"あした", L"明晩"}, "あした");
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"翌日", L"明晩"}));
}

TEST(ProofreadReconversionTest, AdoptedPrefetchCarriesTheSuggestions) {
  ProofreadReconversion test;
  EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
  // The placed selection was already being prefetched when the candidates open.
  test.service.prefetch_selected_reconversion_for_test();
  ASSERT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
  const uint64_t prefetch_generation = test.service.reconversion_generation_for_test();
  test.service.run_pending_proofread_reconversion_for_test();
  // Adopted: the in-flight request stays, rather than being cleared and sent again.
  EXPECT_EQ(test.service.reconversion_generation_for_test(), prefetch_generation);
  test.service.deliver_reconversion_result_for_test({L"あした", L"明晩"}, "あした");
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"翌日", L"明晩"}));
}

TEST(ProofreadReconversionTest, OpenReconversionOfTheSameRangeGetsNoSuggestions) {
  ProofreadReconversion test;
  test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
  EXPECT_EQ(test.Select(), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  // A later select of the same range keeps the open list as it is.
  EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"明晩"}));
}

TEST(ProofreadReconversionTest, RangeWithoutJapaneseOpensNothingEvenWithSuggestions) {
  // Like the conversion key, a range without Japanese opens no reconversion at all.
  ProofreadReconversion test(L"今日はABCの天気");
  EXPECT_EQ(test.Select({3, 3, true, {"abc"}}), SelectResult::Ok);
  ASSERT_NE(test.context.placed, nullptr);
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_TRUE(test.service.pending_reconversion_surface_for_test().empty());
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
}

TEST(ProofreadReconversionTest, SuggestionLikeTheOriginalIsDropped) {
  ProofreadReconversion test;
  // The Host does not offer the original here, so only the original check drops it.
  test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
  EXPECT_EQ(SelectWithSuggestions(test, {"明日", "翌日"}), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"翌日", L"明晩"}));
}

TEST(ProofreadReconversionTest, ChosenSuggestionReplacesWithoutLearning) {
  enum class Path { Enter, Digit, Click };
  for (const auto path : {Path::Enter, Path::Digit, Path::Click}) {
    SCOPED_TRACE(static_cast<int>(path));
    ProofreadReconversion test;
    test.service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal"}})");
    test.service.set_commit_correction_supported_for_test(true);
    test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"},
                                                 "あした");
    EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
    test.service.run_pending_proofread_reconversion_for_test();
    ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
    ASSERT_EQ(test.service.reconversion_shown_candidates_for_test(),
              (std::vector<std::wstring>{L"あした", L"翌日", L"明晩"}));

    KeyboardStateGuard keyboard_state;
    BOOL eaten = FALSE;
    if (path == Path::Enter) {
      ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_DOWN, 0, &eaten), S_OK);
      ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_RETURN, 0, &eaten), S_OK);
    } else if (path == Path::Digit) {
      ASSERT_EQ(test.service.OnKeyDown(&test.context, '2', 0, &eaten), S_OK);
    } else {
      test.service.click_candidate_for_test(1);
    }
    EXPECT_EQ(*test.text, L"今日は翌日の天気");
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_TRUE(test.service.queued_corrections_for_test().empty());
    EXPECT_FALSE(test.service.last_queued_commit_observation_for_test());
    EXPECT_FALSE(test.service.last_queued_typo_observation_for_test());
    EXPECT_FALSE(test.service.last_queued_segments_observation_for_test());
  }
}

TEST(ProofreadReconversionTest, ChosenHostCandidateStillSendsTheReconvertCorrection) {
  ProofreadReconversion test;
  test.service.set_privacy_settings_for_test(R"({"privacy":{"mode":"normal"}})");
  test.service.set_commit_correction_supported_for_test(true);
  test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"},
                                               "あした");
  EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(test.service.OnKeyDown(&test.context, '3', 0, &eaten), S_OK);
  EXPECT_EQ(*test.text, L"今日は明晩の天気");
  const auto corrections = test.service.queued_corrections_for_test();
  ASSERT_EQ(corrections.size(), 1u);
  EXPECT_EQ(corrections[0].kind, "reconvert");
  EXPECT_EQ(corrections[0].reading, "あした");
  EXPECT_EQ(corrections[0].rejected_surface, "明日");
  ASSERT_TRUE(corrections[0].selected_surface.has_value());
  EXPECT_EQ(*corrections[0].selected_surface, "明晩");
}

// DEV-2749: Chromium keeps its page's caret where it was when the TIP selects.
TEST(ProofreadReconversionTest, ChosenCandidateReplacesTheRangeWhereverThePagesCaretIs) {
  for (const size_t page_caret : {size_t{0}, size_t{4}, size_t{8}}) {
    for (const bool click : {false, true}) {
      // After Escape, the application still reports the range the select placed,
      // or the caret the mark over it left at its end.
      for (const auto& [marked, reopen] :
           {std::pair{false, false}, {false, true}, {true, false}, {true, true}}) {
        SCOPED_TRACE(::testing::Message()
                     << page_caret << (click ? " click" : " digit") << (reopen ? " reopened" : "")
                     << (marked ? " marked" : ""));
        ProofreadReconversion test;
        if (marked) test.RunInChromium();
        test.context.page_caret = page_caret;
        test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
        EXPECT_EQ(test.Select(), SelectResult::Ok);
        test.service.run_pending_proofread_reconversion_for_test();
        ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
        KeyboardStateGuard keyboard_state;
        BOOL eaten = FALSE;
        if (reopen) {
          ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_ESCAPE, 0, &eaten), S_OK);
          ASSERT_FALSE(test.service.has_reconversion_ui_for_test());
          ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_CONVERT, 0, &eaten), S_OK);
          ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
        }
        if (click) {
          test.service.click_candidate_for_test(1);
        } else {
          ASSERT_EQ(test.service.OnKeyDown(&test.context, '2', 0, &eaten), S_OK);
        }
        EXPECT_EQ(*test.text, L"今日は明晩の天気");
        EXPECT_EQ(test.context.composition, nullptr);
        EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
        // A standing mark is the composition the text is replaced in.
        EXPECT_EQ(test.context.compositions_started, marked && reopen ? 2 : 1);
      }
    }
  }
}

// DEV-2752: NonConvert switches the form of the range the select placed, not of
// the text at the page's caret, however often it is pressed.
TEST(ProofreadReconversionTest, NonConvertCyclesThePlacedRangeWhereverThePagesCaretIs) {
  enum class App { KeepsSelection, Chromium, ChromiumReportsLater, ChromiumMarked };
  for (const auto app :
       {App::KeepsSelection, App::Chromium, App::ChromiumReportsLater, App::ChromiumMarked}) {
    for (const size_t page_caret : {size_t{0}, size_t{3}, size_t{8}}) {
      for (const bool candidates : {false, true}) {
        SCOPED_TRACE(::testing::Message() << static_cast<int>(app) << " caret " << page_caret
                                          << (candidates ? " candidates" : ""));
        ProofreadReconversion test(L"今日はあしたの天気");
        if (app == App::ChromiumMarked) test.RunInChromium();
        if (app != App::KeepsSelection) test.context.page_caret = page_caret;
        test.context.report_page_caret_later = app == App::ChromiumReportsLater;
        if (candidates)
          test.service.set_reconversion_cache_for_test(&test.context, L"あした", {L"明日"});
        ASSERT_EQ(test.Select({3, 3, candidates, {}}), SelectResult::Ok);
        test.service.run_pending_proofread_reconversion_for_test();
        ASSERT_EQ(test.service.has_reconversion_ui_for_test(), candidates);
        KeyboardStateGuard keyboard_state;
        int presses = 0;
        for (const wchar_t* form :
             {L"アシタ", L"ｱｼﾀ", L"ＡＳＨＩＴＡ", L"ASHITA", L"あした", L"アシタ"}) {
          EXPECT_TRUE(test.PressNonConvert());
          EXPECT_EQ(*test.text, std::wstring(L"今日は") + form + L"の天気");
          EXPECT_EQ(test.context.composition, nullptr);
          ++presses;
          const auto* selected = static_cast<TestRange*>(test.context.selection);
          if (app == App::KeepsSelection || (app == App::ChromiumReportsLater && presses <= 4)) {
            EXPECT_EQ(selected->start(), 3u);
            EXPECT_EQ(selected->end(), 3u + std::wstring(form).size());
          }
          // The report comes between two presses of the same cycle, after a form
          // that differs in length from the range the select placed.
          if (presses == 4 && app == App::ChromiumReportsLater) test.context.ReportPageCaret();
        }
        EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
      }
    }
  }
}

// Whatever stops the second session, the key stays with the TIP, the text is as
// it was and no composition is left. A range still selected can be switched then.
TEST(ProofreadReconversionTest, UnfinishedNonConvertKeepsTheTextAndLeavesNoComposition) {
  enum class Case { Refused, Terminated, Changed, NoSecondLock, SecondLockLater };
  for (const auto reason : {Case::Refused, Case::Terminated, Case::Changed, Case::NoSecondLock,
                            Case::SecondLockLater}) {
    SCOPED_TRACE(static_cast<int>(reason));
    ProofreadReconversion test(L"今日はあしたの天気");
    test.context.page_caret = 0;
    ASSERT_EQ(test.Select({3, 3, false, {}}), SelectResult::Ok);
    std::wstring expected = *test.text;
    KeyboardStateGuard keyboard_state;
    BOOL eaten = FALSE;
    ASSERT_EQ(test.service.OnTestKeyDown(&test.context, VK_NONCONVERT, 0, &eaten), S_OK);
    ASSERT_TRUE(eaten);
    test.context.refuse_composition = reason == Case::Refused;
    if (reason != Case::Refused) {
      test.context.after_lock = [&] {
        ASSERT_NE(test.context.composition, nullptr);
        if (reason == Case::Terminated) {
          (void)test.context.composition_sink->OnCompositionTerminated(1, test.context.composition);
          test.context.composition = nullptr;
        } else if (reason == Case::Changed) {
          expected[3] = (*test.text)[3] = L'い';
        } else if (reason == Case::NoSecondLock) {
          test.context.refused_requests = 1;
        } else {
          test.context.refuse_sync = true;
        }
      };
    }
    eaten = FALSE;
    EXPECT_EQ(test.service.OnKeyDown(&test.context, VK_NONCONVERT, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);
    test.context.refuse_sync = false;
    test.context.RunDeferred();
    EXPECT_EQ(*test.text, expected);
    EXPECT_EQ(test.context.composition, nullptr);
    test.context.refuse_composition = false;
    if (reason == Case::Refused || reason == Case::Terminated) {
      EXPECT_TRUE(test.PressNonConvert());
      EXPECT_EQ(*test.text, L"今日はアシタの天気");
    }
  }
}

// A range the user selected, and the placed one's twin in another document, are
// switched in one session as before.
TEST(ProofreadReconversionTest, NonConvertOnOtherSelectionsUsesNoComposition) {
  ProofreadReconversion test(L"あしたはあしたの天気");
  ASSERT_EQ(test.Select({4, 3, false, {}}), SelectResult::Ok);
  TestRange chosen(&test.context, test.text, 0, 3);
  test.context.selection = &chosen;
  EXPECT_TRUE(test.PressNonConvert());
  EXPECT_EQ(*test.text, L"アシタはあしたの天気");
  EXPECT_EQ(test.context.compositions_started, 0);

  ASSERT_TRUE(test.service.has_proofread_selection_for_test());
  Microsoft::WRL::ComPtr<TestContext> other;
  other.Attach(new TestContext(true));
  other->selectable = true;
  other->composable = true;
  auto text = std::make_shared<std::wstring>(L"あしたはあしたの天気");
  TestRange twin(other.Get(), text, 4, 7);
  other->selection = &twin;
  EXPECT_TRUE(test.PressNonConvert(other.Get()));
  EXPECT_EQ(*text, L"あしたはアシタの天気");
  EXPECT_EQ(other->compositions_started, 0);
}

// The range a press put back goes with the document and with the TIP.
TEST(ProofreadReconversionTest, SwitchedRangeIsDroppedWithItsContextAndTheTip) {
  for (const bool pop : {false, true}) {
    SCOPED_TRACE(pop ? "pop" : "deactivate");
    ProofreadReconversion test(L"今日はあしたの天気");
    ASSERT_EQ(test.Select({3, 3, false, {}}), SelectResult::Ok);
    ASSERT_TRUE(test.PressNonConvert());
    ASSERT_EQ(*test.text, L"今日はアシタの天気");
    ASSERT_TRUE(test.service.has_proofread_selection_for_test());
    if (pop) {
      EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK);
    } else {
      test.service.Deactivate();
    }
    EXPECT_FALSE(test.service.has_proofread_selection_for_test());
  }
}

// M16 (DEV-2752): the prompt window's result replaces the range the select
// placed, though the window took the focus in between.
TEST(ProofreadReconversionTest, PromptResultReplacesThePlacedRangeWhereverThePagesCaretIs) {
  // The second is longer than a reconversion takes.
  for (const auto& [word, marked] : {std::pair{std::wstring(L"明日"), false},
                                     {std::wstring(300, L'明'), false},
                                     {std::wstring(L"明日"), true}}) {
    for (const size_t page_caret : {size_t{0}, 3 + word.size() + 3}) {
      SCOPED_TRACE(::testing::Message()
                   << word.size() << " caret " << page_caret << (marked ? " marked" : ""));
      ProofreadReconversion test(L"今日は" + word + L"の天気");
      const azookey::tsf::ScopedFocusClassificationForTest focus(
          azookey::tsf::InputScopeClass::Normal);
      if (marked) test.RunInChromium();
      test.context.page_caret = page_caret;
      test.OpenPrompt({3, word.size(), marked, {}});
      ASSERT_EQ(test.context.compositions_started, marked ? 1 : 0);
      ASSERT_EQ(test.service.magic_conversion_selection_for_test(), word);
      test.service.deliver_transform_answer_for_test("tomorrow");
      test.service.apply_magic_conversion_for_test();
      EXPECT_EQ(*test.text, L"今日はtomorrowの天気");
      EXPECT_EQ(test.context.composition, nullptr);
    }
  }
}

TEST(ProofreadReconversionTest, PromptResultOnTheUsersSelectionUsesNoComposition) {
  ProofreadReconversion test(L"明日は明日の天気");
  const azookey::tsf::ScopedFocusClassificationForTest focus(azookey::tsf::InputScopeClass::Normal);
  TestRange chosen(&test.context, test.text, 0, 2);
  test.OpenPrompt({3, 2, false, {}}, &chosen);
  test.service.deliver_transform_answer_for_test("tomorrow");
  test.service.apply_magic_conversion_for_test();
  EXPECT_EQ(*test.text, L"tomorrowは明日の天気");
  EXPECT_EQ(test.context.compositions_started, 0);
}

// DEV-2753: Chromium does not show the selection, so a composition underlines the
// range until a candidate is chosen in it, and the list opens at the range.
TEST(ProofreadReconversionTest, ChromiumShowsThePlacedRangeUntilTheChoice) {
  constexpr TfGuidAtom kAtoms[azookey::tsf::kDisplayAttributeKindCount] = {11, 12, 13, 14};
  ProofreadReconversion test;
  test.RunInChromium();
  TestAttribute attribute;
  test.context.attribute = &attribute;
  test.service.set_display_attribute_atoms_for_test(kAtoms);
  bool composed = false;
  test.view.on_text_ext = [&] { composed = test.context.composition != nullptr; };
  test.OpenCandidates();
  EXPECT_NE(test.context.composition, nullptr);
  EXPECT_EQ(attribute.atom,
            kAtoms[static_cast<size_t>(azookey::tsf::DisplayAttributeKind::FocusedSegment)]);
  EXPECT_EQ(attribute.start, 3u);
  EXPECT_EQ(attribute.end, 5u);
  // Only within a composition does Chromium answer with the range's place.
  EXPECT_TRUE(composed);
  EXPECT_EQ(*test.text, L"今日は明日の天気");

  KeyboardStateGuard keyboard_state;
  EXPECT_TRUE(test.Key(VK_DOWN));
  EXPECT_NE(test.context.composition, nullptr);
  EXPECT_TRUE(test.Key(VK_RETURN));
  EXPECT_EQ(*test.text, L"今日は明晩の天気");
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(test.context.compositions_started, 1);
  EXPECT_EQ(attribute.atom, static_cast<TfGuidAtom>(TF_INVALID_GUIDATOM));
  EXPECT_EQ(test.context.page_caret, 5u);
}

// Every way out without a choice ends the composition and keeps the text.
TEST(ProofreadReconversionTest, EveryEndOfTheMarkKeepsTheText) {
  struct Way {
    const char* name;
    bool candidates;  // Whether the list is open, or still awaited.
    std::function<void(ProofreadReconversion&)> leave;
  };
  const Way ways[] = {
      {"escape", true, [](auto& test) { EXPECT_TRUE(test.Key(VK_ESCAPE)); }},
      {"key for the application", true, [](auto& test) { EXPECT_FALSE(test.TestKey(VK_LEFT)); }},
      {"input", true, [](auto& test) { EXPECT_TRUE(test.TestKey('A')); }},
      {"key while off", true,
       [](auto& test) {
         test.service.set_keyboard_open_for_test(false);
         EXPECT_FALSE(test.TestKey('A'));
       }},
      {"awaited, escape", false, [](auto& test) { EXPECT_FALSE(test.TestKey(VK_ESCAPE)); }},
      {"awaited, input", false, [](auto& test) { EXPECT_TRUE(test.TestKey('A')); }},
      {"awaited, convert in a secure field", false,
       [](auto& test) {
         test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
         EXPECT_FALSE(test.Key(VK_CONVERT));
       }},
      {"focus", true, [](auto& test) { EXPECT_EQ(test.service.OnSetFocus(FALSE), S_OK); }},
      {"thread focus", true, [](auto& test) { EXPECT_EQ(test.service.OnKillThreadFocus(), S_OK); }},
      {"pop", true, [](auto& test) { EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK); }},
      {"push", true, [](auto& test) { EXPECT_EQ(test.service.OnPushContext(nullptr), S_OK); }},
      {"session end", true, [](auto& test) { test.service.end_proofread_session_for_test(); }},
      {"deactivate", true, [](auto& test) { EXPECT_EQ(test.service.Deactivate(), S_OK); }},
      {"no candidates", false,
       [](auto& test) { test.service.deliver_reconversion_result_for_test({}); }},
      {"host lost", false,
       [](auto& test) {
         test.service.set_ipc_host_unavailable_for_test(true);
         test.service.process_candidates_ready_for_test();
       }},
      {"changed range", true,
       [](auto& test) { EXPECT_EQ(test.Select({100, 1, true, {}}), SelectResult::InvalidRange); }},
  };
  for (const auto& way : ways) {
    for (const size_t page_caret : {size_t{0}, size_t{4}, size_t{8}}) {
      SCOPED_TRACE(::testing::Message() << way.name << " caret " << page_caret);
      ProofreadReconversion test;
      test.RunInChromium(page_caret);
      KeyboardStateGuard keyboard_state;
      if (way.candidates) {
        test.OpenCandidates();
      } else {
        ASSERT_EQ(test.Select(), SelectResult::Ok);
        test.service.run_pending_proofread_reconversion_for_test();
        ASSERT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
      }
      ASSERT_NE(test.context.composition, nullptr);
      way.leave(test);
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_EQ(*test.text, L"今日は明日の天気");
      EXPECT_EQ(test.context.page_caret, 5u);
      EXPECT_EQ(test.context.compositions_started, 1);
    }
  }
}

// Where the caret an ended mark left still stands for its range: not after the
// document lost the focus, however late the application lets the mark end.
TEST(ProofreadReconversionTest, LeavingTheDocumentKeepsNoMarkedRange) {
  enum class Way { Stay, Alphanumeric, KeyFocus, Document, Thread, Pop, Destroy, Deactivate };
  enum class Then { NonConvert, Convert, Prompt };
  for (const Way way : {Way::Stay, Way::Alphanumeric, Way::KeyFocus, Way::Document, Way::Thread,
                        Way::Pop, Way::Destroy, Way::Deactivate}) {
    for (const Then then : {Then::NonConvert, Then::Convert, Then::Prompt}) {
      for (const bool escape : {false, true}) {
        // Only a key ends the mark in these two.
        if (!escape && (way == Way::Stay || way == Way::Alphanumeric)) continue;
        for (const bool queued : {false, true}) {
          SCOPED_TRACE(::testing::Message()
                       << static_cast<int>(way) << " then " << static_cast<int>(then)
                       << (escape ? " escape" : "") << (queued ? " queued" : ""));
          const azookey::tsf::ScopedFocusClassificationForTest focus(
              azookey::tsf::InputScopeClass::Normal);
          ProofreadReconversion test(L"今日はあしたの天気");
          test.RunInChromium();
          test.AllowPrompt();
          KeyboardStateGuard keyboard_state;
          TestDocumentMgr document;
          ASSERT_EQ(test.Select({3, 3, true, {}}), SelectResult::Ok);
          ASSERT_NE(test.context.composition, nullptr);
          test.context.refuse_sync = queued;
          if (escape) {
            EXPECT_FALSE(test.TestKey(VK_ESCAPE));
          }
          switch (way) {
            case Way::Stay:
              break;
            case Way::Alphanumeric:
              // Two presses too far apart for the prompt window.
              for (const uint64_t at_ms : {1000, 9000}) {
                test.service.set_double_tap_now_for_test(at_ms);
                EXPECT_TRUE(test.Key(VK_OEM_ATTN));
              }
              break;
            case Way::KeyFocus:
              EXPECT_EQ(test.service.OnSetFocus(FALSE), S_OK);
              break;
            case Way::Document:
              EXPECT_EQ(test.service.OnSetFocus(nullptr, &document), S_OK);
              break;
            case Way::Thread:
              EXPECT_EQ(test.service.OnKillThreadFocus(), S_OK);
              EXPECT_EQ(test.service.OnSetThreadFocus(), S_OK);
              break;
            case Way::Pop:
              EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK);
              break;
            case Way::Destroy:
              test.context.document = &document;
              EXPECT_EQ(test.service.OnUninitDocumentMgr(&document), S_OK);
              test.context.document = nullptr;
              break;
            case Way::Deactivate:
              EXPECT_EQ(test.service.Deactivate(), S_OK);
              break;
          }
          test.context.refuse_sync = false;
          test.context.RunDeferred();
          EXPECT_EQ(test.context.composition, nullptr);
          EXPECT_EQ(*test.text, L"今日はあしたの天気");
          // Back in the document, the caret where the mark left it.
          test.service.set_text_edit_context_for_test(&test.context);
          const bool stands = way == Way::Stay || way == Way::Alphanumeric;
          if (then == Then::NonConvert) {
            // The switch drops what nonconvert goes on from, as after a commit.
            EXPECT_EQ(test.service.has_character_form_state_for_test(), way == Way::Stay);
          } else if (then == Then::Convert) {
            (void)test.Key(VK_CONVERT);
            EXPECT_EQ(test.service.pending_reconversion_surface_for_test() == "あした", stands);
          } else {
            ASSERT_TRUE(test.service.create_candidate_window_for_test());
            test.DoubleTapAlnum();
            EXPECT_EQ(test.service.magic_conversion_selection_for_test() == L"あした", stands);
          }
        }
      }
    }
  }
}

// A modifier alone and the list's own keys leave the mark; so does Convert while
// the candidates it would ask for are on their way.
TEST(ProofreadReconversionTest, MarkStandsWhileItsCandidatesDo) {
  ProofreadReconversion test;
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_FALSE(test.TestKey(VK_SHIFT));
  EXPECT_NE(test.context.composition, nullptr);
  EXPECT_TRUE(test.TestKey(VK_CONVERT));
  EXPECT_TRUE(test.Key(VK_CONVERT));
  EXPECT_NE(test.context.composition, nullptr);
  test.service.deliver_reconversion_result_for_test({L"あした", L"明晩"});
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_TRUE(test.TestKey(VK_DOWN));
  EXPECT_NE(test.context.composition, nullptr);
}

// Candidates that will not open leave no mark either.
TEST(ProofreadReconversionTest, CandidatesThatCannotOpenEndTheMark) {
  for (const bool unfocused : {false, true}) {
    SCOPED_TRACE(unfocused ? "unfocused" : "secure");
    ProofreadReconversion test;
    test.RunInChromium();
    ASSERT_EQ(test.Select(), SelectResult::Ok);
    ASSERT_NE(test.context.composition, nullptr);
    if (unfocused) {
      test.service.set_text_edit_context_for_test(nullptr);
    } else {
      test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
    }
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
  }
}

// Only a range that gets candidates is marked, and only in Chromium's windows.
TEST(ProofreadReconversionTest, OtherRangesAndApplicationsGetNoMark) {
  using Request = azookey::ipc::proofread::SelectRequest;
  struct Case {
    const char* name;
    const wchar_t* window;
    std::wstring word;
    bool reconvert;
    bool secure;
    int compositions;
  };
  const Case cases[] = {
      {"marked", L"Chrome_WidgetWin_1", L"明日", true, false, 1},
      {"longest", L"Chrome_WidgetWin_1", std::wstring(256, L'明'), true, false, 1},
      {"too long", L"Chrome_WidgetWin_1", std::wstring(257, L'明'), true, false, 0},
      {"no Japanese", L"Chrome_WidgetWin_1", L"ABC", true, false, 0},
      {"selection only", L"Chrome_WidgetWin_1", L"明日", false, false, 0},
      {"secure", L"Chrome_WidgetWin_1", L"明日", true, true, 0},
      {"another application", L"Notepad_DEV2753", L"明日", true, false, 0},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.name);
    ProofreadReconversion test(L"今日は" + item.word + L"の天気");
    ChromiumWindow window(item.window);
    test.view.window = window.hwnd;
    test.context.view = &test.view;
    if (item.secure) test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
    EXPECT_EQ(test.Select(Request{3, item.word.size(), item.reconvert, {}}), SelectResult::Ok);
    EXPECT_EQ(test.context.compositions_started, item.compositions);
  }
}

// Without a composition the candidates open as in any other application.
TEST(ProofreadReconversionTest, RefusedMarkStillOpensTheCandidates) {
  ProofreadReconversion test;
  test.RunInChromium();
  test.context.refuse_composition = true;
  test.OpenCandidates();
  test.context.refuse_composition = false;
  KeyboardStateGuard keyboard_state;
  EXPECT_TRUE(test.Key('2'));
  EXPECT_EQ(*test.text, L"今日は明晩の天気");
}

// A select over an open list: that list's selection change comes after the new
// mark started, and must not end it.
TEST(ProofreadReconversionTest, NextSelectMovesTheMark) {
  for (const bool reopened : {false, true}) {
    SCOPED_TRACE(reopened ? "list without a mark" : "marked list");
    ProofreadReconversion test;
    test.RunInChromium(8);
    KeyboardStateGuard keyboard_state;
    test.OpenCandidates();
    if (reopened) {
      ASSERT_TRUE(test.Key(VK_ESCAPE));
      ASSERT_TRUE(test.Key(VK_CONVERT));
      ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
      ASSERT_EQ(test.context.composition, nullptr);
    }
    ASSERT_EQ(test.Select(ProofreadReconversion::kToday), SelectResult::Ok);
    ChangedSelectionRecord record;
    EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_NE(test.context.composition, nullptr);
    EXPECT_EQ(test.context.compositions_started, 2);
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_EQ(test.service.pending_reconversion_surface_for_test(), "今日");
    EXPECT_NE(test.context.composition, nullptr);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
  }
}

// Chromium garbles the text when a composition starts under the lock that ends
// another, so a select queued behind an end goes without a mark.
TEST(ProofreadReconversionTest, SelectBehindAQueuedEndGetsNoMark) {
  ProofreadReconversion test;
  test.RunInChromium(8);
  KeyboardStateGuard keyboard_state;
  test.OpenCandidates();
  test.context.refuse_sync = true;
  EXPECT_TRUE(test.Key(VK_ESCAPE));
  EXPECT_NE(test.context.composition, nullptr);
  (void)test.Select(ProofreadReconversion::kToday);
  test.context.refuse_sync = false;
  test.context.RunDeferred();
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(test.context.compositions_started, 1);
  EXPECT_EQ(*test.text, L"今日は明日の天気");
  // The next one is marked again.
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  EXPECT_EQ(test.context.compositions_started, 2);
}

// The application ended the composition, as at a click: nothing is written to it
// and the caret stays where the user put it.
TEST(ProofreadReconversionTest, MarkTheApplicationEndedIsLetGo) {
  ProofreadReconversion test;
  test.RunInChromium();
  test.OpenCandidates();
  (void)test.context.composition_sink->OnCompositionTerminated(1, test.context.composition);
  test.context.composition = nullptr;
  TestRange clicked(&test.context, test.text, 1, 1);
  test.context.selection = &clicked;
  ChangedSelectionRecord record;
  EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.context.selection, &clicked);
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

// While the list still shows, a choice starts a composition of its own.
TEST(ProofreadReconversionTest, ChoiceAfterTheApplicationEndedTheMarkStillReplaces) {
  ProofreadReconversion test;
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  test.OpenCandidates();
  (void)test.context.composition_sink->OnCompositionTerminated(1, test.context.composition);
  test.context.composition = nullptr;
  EXPECT_TRUE(test.Key(VK_RETURN));
  EXPECT_EQ(test.context.compositions_started, 2);
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(*test.text, L"今日はあしたの天気");
}

// Chromium reports the caret only after the lock, so the TIP places it itself.
TEST(ProofreadReconversionTest, EndedMarkLeavesTheCaretAtItsEnd) {
  ProofreadReconversion test;
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  test.context.report_page_caret_later = true;
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  EXPECT_FALSE(test.TestKey(VK_ESCAPE));
  const auto* selected = static_cast<TestRange*>(test.context.selection);
  EXPECT_EQ(selected->start(), 5u);
  EXPECT_EQ(selected->end(), 5u);
}

// The mark another document holds back is none of this one's choice.
TEST(ProofreadReconversionTest, ChoiceElsewhereLeavesAMarkStillToEndAlone) {
  TestContext next;
  const auto text = std::make_shared<std::wstring>(L"今日は明日の天気");
  TestRange chosen(&next, text, 3, 5);
  ProofreadReconversion test;
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  const std::wstring before = *test.text;
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  test.context.refuse_sync = true;
  EXPECT_FALSE(test.TestKey(VK_ESCAPE));
  ASSERT_NE(test.context.composition, nullptr);
  next.selectable = true;
  next.composable = true;
  next.view = &test.view;
  next.selection = &chosen;
  test.service.set_text_edit_context_for_test(&next);
  test.service.set_reconversion_cache_for_test(&next, L"明日", {L"あした", L"明晩"});
  for (const WPARAM key : {VK_CONVERT, VK_RETURN}) {
    BOOL eaten = FALSE;
    EXPECT_EQ(test.service.OnKeyDown(&next, key, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);
  }
  EXPECT_EQ(*text, L"今日はあしたの天気");
  test.context.refuse_sync = false;
  test.context.RunDeferred();
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(*test.text, before);
}

// The caret an ended mark left stands for the range only while it is there.
TEST(ProofreadReconversionTest, MovedCaretNoLongerStandsForTheMarkedRange) {
  ProofreadReconversion test(L"今日はあしたと明日");
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  ASSERT_EQ(test.Select({3, 3, true, {}}), SelectResult::Ok);
  ASSERT_FALSE(test.TestKey(VK_ESCAPE));
  ASSERT_EQ(test.context.composition, nullptr);
  TestRange elsewhere(&test.context, test.text, 1, 1);
  test.context.selection = &elsewhere;
  ChangedSelectionRecord record;
  EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
  // Back at the range's end by the user's own hand.
  TestRange back(&test.context, test.text, 6, 6);
  test.context.selection = &back;
  EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
  EXPECT_FALSE(test.service.has_character_form_state_for_test());
  EXPECT_FALSE(test.Key(VK_NONCONVERT));
  EXPECT_EQ(*test.text, L"今日はあしたと明日");
  EXPECT_TRUE(test.Key(VK_CONVERT));
  EXPECT_EQ(test.service.pending_reconversion_surface_for_test(), "今日はあしたと明日");
}

// What a real switch left is not the mark's: a moved caret keeps it, as after
// any other commit.
TEST(ProofreadReconversionTest, MovedCaretKeepsWhatNonConvertWrote) {
  ProofreadReconversion test(L"今日はあしたと明日");
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  ASSERT_EQ(test.Select({3, 3, true, {}}), SelectResult::Ok);
  ASSERT_FALSE(test.TestKey(VK_ESCAPE));
  ASSERT_TRUE(test.Key(VK_NONCONVERT));
  ASSERT_EQ(*test.text, L"今日はアシタと明日");
  TestRange elsewhere(&test.context, test.text, 1, 1);
  test.context.selection = &elsewhere;
  ChangedSelectionRecord record;
  EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
  TestRange back(&test.context, test.text, 6, 6);
  test.context.selection = &back;
  EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
  EXPECT_TRUE(test.Key(VK_NONCONVERT));
  EXPECT_EQ(*test.text, L"今日はｱｼﾀと明日");
}

// Candidates still to open go with the mark a key ended. Without a mark they
// open as before.
TEST(ProofreadReconversionTest, KeyThatEndsTheMarkDropsItsUnopenedCandidates) {
  for (const bool chromium : {false, true}) {
    SCOPED_TRACE(chromium ? "chromium" : "other");
    ProofreadReconversion test;
    if (chromium) test.RunInChromium();
    KeyboardStateGuard keyboard_state;
    test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
    ASSERT_EQ(test.Select(), SelectResult::Ok);
    EXPECT_FALSE(test.TestKey(VK_ESCAPE));
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_EQ(test.service.has_reconversion_ui_for_test(), !chromium);
    if (chromium) continue;
    // The next select's own notice closes the list, not what it is to open.
    test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
    ASSERT_EQ(test.Select(), SelectResult::Ok);
    ChangedSelectionRecord record;
    EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
    test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_TRUE(test.service.has_reconversion_ui_for_test());
  }
}

// While the application holds the end of a mark back, nothing starts a second
// composition over it: nonconvert waits or goes on after the end, and a choice
// is written in the one that stands.
TEST(ProofreadReconversionTest, NothingComposesOverAMarkStillToEnd) {
  enum class Then { HeldNonConvert, NonConvert, Choice };
  for (const Then then : {Then::HeldNonConvert, Then::NonConvert, Then::Choice}) {
    SCOPED_TRACE(static_cast<int>(then));
    ProofreadReconversion test(L"今日はあしたの天気");
    test.RunInChromium();
    KeyboardStateGuard keyboard_state;
    test.service.set_reconversion_cache_for_test(&test.context, L"あした", {L"明日", L"明晩"});
    ASSERT_EQ(test.Select({3, 3, true, {}}), SelectResult::Ok);
    test.context.refuse_sync = true;
    EXPECT_FALSE(test.TestKey(VK_ESCAPE));
    ASSERT_NE(test.context.composition, nullptr);
    test.context.refuse_sync = then == Then::HeldNonConvert;
    if (then == Then::Choice) {
      EXPECT_TRUE(test.Key(VK_CONVERT));
      ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
      EXPECT_TRUE(test.Key(VK_RETURN));
    } else {
      EXPECT_TRUE(test.Key(VK_NONCONVERT));
    }
    const std::wstring expected = then == Then::HeldNonConvert ? L"今日はあしたの天気"
                                  : then == Then::NonConvert   ? L"今日はアシタの天気"
                                                               : L"今日は明日の天気";
    EXPECT_EQ(*test.text, expected);
    test.context.refuse_sync = false;
    test.context.RunDeferred();
    EXPECT_EQ(*test.text, expected);
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(test.context.compositions_started, 1);
  }
}

// Nor does it once the text before it is no longer the marked one.
TEST(ProofreadReconversionTest, EditedTextNoLongerStandsForTheMarkedRange) {
  for (const bool edited : {false, true}) {
    SCOPED_TRACE(edited ? "edited" : "as it was");
    ProofreadReconversion test(L"今日はあしたと明日");
    test.RunInChromium();
    KeyboardStateGuard keyboard_state;
    ASSERT_EQ(test.Select({3, 3, true, {}}), SelectResult::Ok);
    ASSERT_FALSE(test.TestKey(VK_ESCAPE));
    if (edited) test.text->replace(3, 3, L"みらい");
    ChangedSelectionRecord record;
    EXPECT_EQ(test.service.OnEndEdit(&test.context, 1, &record), S_OK);
    EXPECT_TRUE(test.Key(VK_CONVERT));
    EXPECT_EQ(test.service.pending_reconversion_surface_for_test(),
              edited ? "今日はみらいと明日" : "あした");
  }
}

// Without any lock for the choice the mark stays the list's: Escape ends it, and
// another choice still writes in it.
TEST(ProofreadReconversionTest, RefusedChoiceKeepsTheMarkForTheNextKey) {
  for (const bool escape : {false, true}) {
    SCOPED_TRACE(escape ? "escape" : "enter");
    ProofreadReconversion test;
    test.RunInChromium();
    KeyboardStateGuard keyboard_state;
    test.OpenCandidates();
    test.context.permit = false;
    (void)test.Key(VK_RETURN);
    EXPECT_NE(test.context.composition, nullptr);
    test.context.permit = true;
    EXPECT_TRUE(test.Key(escape ? VK_ESCAPE : VK_RETURN));
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(test.context.compositions_started, 1);
    EXPECT_EQ(*test.text, escape ? L"今日は明日の天気" : L"今日はあしたの天気");
  }
}

// A context that is gone gives no lock, which must not keep later marks away.
TEST(ProofreadReconversionTest, PoppedContextLetsTheMarkGo) {
  // The next document outlives the service, which holds on to its range.
  TestContext next;
  const auto text = std::make_shared<std::wstring>(L"今日は明日の天気");
  TestRange window(&next, text, 0, text->size());
  ProofreadReconversion test;
  test.RunInChromium();
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  ASSERT_EQ(test.context.compositions_started, 1);
  test.context.permit = false;
  EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK);
  next.selectable = true;
  next.composable = true;
  next.view = &test.view;
  next.page_caret = 0;
  test.service.set_text_edit_context_for_test(&next);
  test.service.begin_proofread_session_for_test(&next, &window, *text);
  EXPECT_EQ(test.Select(), SelectResult::Ok);
  EXPECT_EQ(next.compositions_started, 1);
}

// A choice made while the select session waits writes first: no mark over it.
TEST(ProofreadReconversionTest, QueuedSelectBehindAChoiceGetsNoMark) {
  ProofreadReconversion test;
  test.RunInChromium();
  KeyboardStateGuard keyboard_state;
  test.context.refuse_composition = true;
  test.OpenCandidates();
  ASSERT_EQ(test.context.compositions_started, 0);
  test.context.refuse_composition = false;
  test.context.refuse_sync = true;
  test.service.apply_proofread_selection_for_test(ProofreadReconversion::kToday);
  test.service.click_candidate_for_test(1);
  test.context.refuse_sync = false;
  test.context.RunDeferred();
  EXPECT_EQ(test.context.compositions_started, 0);
  EXPECT_EQ(test.context.composition, nullptr);
}

// A choice still queued is dropped by Escape: its session ends the mark only.
TEST(ProofreadReconversionTest, QueuedChoiceInTheMarkIsDroppedByEscape) {
  for (const bool escape : {false, true}) {
    SCOPED_TRACE(escape ? "escape" : "granted");
    ProofreadReconversion test;
    test.RunInChromium();
    KeyboardStateGuard keyboard_state;
    test.OpenCandidates();
    test.context.refuse_sync = true;
    test.service.click_candidate_for_test(1);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
    if (escape) {
      EXPECT_TRUE(test.Key(VK_ESCAPE));
    }
    test.context.refuse_sync = false;
    test.context.RunDeferred();
    EXPECT_EQ(*test.text, escape ? L"今日は明日の天気" : L"今日は明晩の天気");
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(test.context.page_caret, 5u);
  }
}

// Without any lock the mark cannot end: the next key tries again, and after
// Deactivate the underline stays with the application. The text never changes.
TEST(ProofreadReconversionTest, MarkWithoutALockEndsAtTheNextKey) {
  for (const bool deactivate : {false, true}) {
    SCOPED_TRACE(deactivate ? "deactivate" : "next key");
    ProofreadReconversion test;
    test.RunInChromium();
    KeyboardStateGuard keyboard_state;
    test.OpenCandidates();
    test.context.permit = false;
    if (deactivate) {
      EXPECT_EQ(test.service.Deactivate(), S_OK);
    } else {
      EXPECT_TRUE(test.Key(VK_ESCAPE));
    }
    EXPECT_NE(test.context.composition, nullptr);
    test.context.permit = true;
    if (!deactivate) {
      EXPECT_FALSE(test.TestKey(VK_LEFT));
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_EQ(test.context.page_caret, 5u);
    }
    EXPECT_EQ(*test.text, L"今日は明日の天気");
  }
}

// DEV-2753 (review of DEV-2752): when the second lock comes only later, the user
// may have moved the selection meanwhile, and the range must not take it back.
TEST(ProofreadReconversionTest, QueuedEndLeavesASelectionTheUserMoved) {
  for (const bool moved : {false, true}) {
    SCOPED_TRACE(moved ? "moved" : "still selected");
    ProofreadReconversion test(L"今日はあしたの天気");
    ASSERT_EQ(test.Select({3, 3, false, {}}), SelectResult::Ok);
    KeyboardStateGuard keyboard_state;
    test.context.after_lock = [&] { test.context.refuse_sync = true; };
    EXPECT_TRUE(test.Key(VK_NONCONVERT));
    ASSERT_NE(test.context.composition, nullptr);
    ASSERT_EQ(test.context.deferred.size(), 1u);
    TestRange clicked(&test.context, test.text, 8, 8);
    if (moved) test.context.selection = &clicked;
    test.context.refuse_sync = false;
    test.context.RunDeferred();
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(*test.text, L"今日はあしたの天気");
    const auto* selected = static_cast<TestRange*>(test.context.selection);
    EXPECT_EQ(selected->start(), moved ? 8u : 3u);
    EXPECT_EQ(selected->end(), moved ? 8u : 6u);
  }
}

// DEV-2753 (review of DEV-2752): what a focus change or Deactivate inside the
// application's calls dropped does not come back with the result.
TEST(ProofreadReconversionTest, NonConvertRestoresNoStateALifecycleChangeDropped) {
  for (const bool deactivate : {false, true}) {
    // The second press goes on from the caret an earlier one left.
    for (const int presses : {1, 2}) {
      SCOPED_TRACE(::testing::Message() << (deactivate ? "deactivate" : "focus") << presses);
      ProofreadReconversion test(L"今日はあしたの天気");
      test.context.page_caret = 0;
      ASSERT_EQ(test.Select({3, 3, false, {}}), SelectResult::Ok);
      KeyboardStateGuard keyboard_state;
      if (presses == 2) {
        ASSERT_TRUE(test.PressNonConvert());
      }
      int locks = 0;
      std::function<void()> leave = [&] {
        // The press that reads the caret first asks for one more lock.
        if (++locks < presses) {
          test.context.after_lock = leave;
          return;
        }
        if (deactivate) {
          EXPECT_EQ(test.service.Deactivate(), S_OK);
        } else {
          EXPECT_EQ(test.service.OnSetFocus(FALSE), S_OK);
        }
        ASSERT_FALSE(test.service.has_character_form_state_for_test());
      };
      test.context.after_lock = leave;
      EXPECT_TRUE(test.Key(VK_NONCONVERT));
      EXPECT_GE(locks, presses);
      EXPECT_FALSE(test.service.has_character_form_state_for_test());
    }
  }
}

// Bracket pairing that wraps the selection, or with `wrap` false replaces it, on
// a layout whose VK_OEM_4 is [ and VK_OEM_6 is ].
class WrapsSelection {
 public:
  explicit WrapsSelection(ProofreadReconversion& test, bool wrap = true) : test_(test) {
    azookey::core::BracketSettings settings;
    settings.pairing.enabled = true;
    settings.pairing.wrap_selection = wrap;
    test_.service.set_bracket_settings_for_test(settings);
    azookey::tsf::testing::SetTranslateBracketCharacterForTest(
        [](WPARAM key, LPARAM) -> std::optional<WCHAR> {
          return key == VK_OEM_4   ? std::optional<WCHAR>(L'[')
                 : key == VK_OEM_6 ? std::optional<WCHAR>(L']')
                                   : std::nullopt;
        });
  }
  ~WrapsSelection() { azookey::tsf::testing::ClearTranslateBracketCharacterForTest(); }
  // Whether both key callbacks kept the key from the application.
  bool Press(TestContext* target = nullptr, WPARAM key = VK_OEM_4) {
    if (!target) target = &test_.context;
    BOOL tested = FALSE;
    BOOL eaten = FALSE;
    EXPECT_EQ(test_.service.OnTestKeyDown(target, key, 0, &tested), S_OK);
    EXPECT_EQ(test_.service.OnKeyDown(target, key, 0, &eaten), S_OK);
    return tested && eaten;
  }

 private:
  ProofreadReconversion& test_;
  KeyboardStateGuard keyboard_state_;
};

// DEV-2894: an opening bracket wraps the range the select placed, not the text
// at the page's caret, and leaves the caret behind the closing one.
TEST(ProofreadReconversionTest, BracketWrapsThePlacedRangeWhereverThePagesCaretIs) {
  for (const auto page_caret : {std::optional<size_t>{}, std::optional<size_t>{0},
                                std::optional<size_t>{4}, std::optional<size_t>{8}}) {
    for (const bool candidates : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "caret " << (page_caret ? int(*page_caret) : -1)
                                        << (candidates ? " candidates" : ""));
      ProofreadReconversion test;
      WrapsSelection bracket(test);
      test.context.page_caret = page_caret;
      if (candidates) {
        test.OpenCandidates();
      } else {
        ASSERT_EQ(test.Select(false), SelectResult::Ok);
      }
      ASSERT_FALSE(test.service.has_active_context_for_test());
      EXPECT_TRUE(bracket.Press());
      EXPECT_EQ(*test.text, L"今日は「明日」の天気");
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
      // The key counts as an insertion, as every bracket the TIP writes does.
      EXPECT_TRUE(test.service.active_context_is_for_test(&test.context));
      const auto* selected = static_cast<TestRange*>(test.context.selection);
      EXPECT_EQ(selected->start(), 7u);
      EXPECT_EQ(selected->end(), 7u);
    }
  }
}

// In a Chromium window that is the range without a mark, as one without Japanese
// is: it still stands selected when the bracket comes.
TEST(ProofreadReconversionTest, BracketWrapsTheUnmarkedRangeInChromium) {
  ProofreadReconversion test(L"今日はTokyoの天気");
  test.RunInChromium();
  WrapsSelection bracket(test);
  ASSERT_EQ(test.Select({3, 5, true, {}}), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_EQ(test.context.composition, nullptr);
  EXPECT_TRUE(bracket.Press());
  EXPECT_EQ(*test.text, L"今日は「Tokyo」の天気");
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(test.context.page_caret, 10u);
}

// Whatever stops the second session, the key stays with the TIP, the text is as
// it was and no composition is left once the application grants a lock again.
TEST(ProofreadReconversionTest, UnfinishedWrapKeepsTheTextAndLeavesNoComposition) {
  enum class Case {
    Refused,
    Terminated,
    Changed,
    NoSecondLock,
    EndRunsLater,
    EndRefusedToo,
    EndDropped
  };
  for (const auto reason : {Case::Refused, Case::Terminated, Case::Changed, Case::NoSecondLock,
                            Case::EndRunsLater, Case::EndRefusedToo, Case::EndDropped}) {
    SCOPED_TRACE(static_cast<int>(reason));
    ProofreadReconversion test;
    WrapsSelection bracket(test);
    test.context.page_caret = 0;
    ASSERT_EQ(test.Select(false), SelectResult::Ok);
    std::wstring expected = *test.text;
    test.context.refuse_composition = reason == Case::Refused;
    // The key's read session comes first, then the one that composes.
    int locks = 0;
    std::function<void()> composed = [&] {
      if (++locks == 1) {
        test.context.after_lock = composed;
        return;
      }
      ASSERT_NE(test.context.composition, nullptr);
      if (reason == Case::Terminated) {
        (void)test.context.composition_sink->OnCompositionTerminated(1, test.context.composition);
        test.context.composition = nullptr;
      } else if (reason == Case::Changed) {
        expected[3] = (*test.text)[3] = L'昨';
      } else if (reason == Case::NoSecondLock) {
        test.context.refused_requests = 1;
      } else if (reason == Case::EndRefusedToo) {
        test.context.refused_requests = 2;
      } else {
        test.context.refuse_sync = true;
      }
    };
    if (reason != Case::Refused) test.context.after_lock = composed;
    EXPECT_TRUE(test.Key(VK_OEM_4));
    EXPECT_EQ(locks, reason == Case::Refused ? 0 : 2);
    EXPECT_EQ(*test.text, expected);
    EXPECT_FALSE(test.service.has_active_context_for_test());
    test.context.refuse_sync = false;
    if (reason == Case::EndRunsLater) test.context.RunDeferred();
    if (reason == Case::EndDropped) test.context.RunDeferred(false);
    if (reason == Case::EndRefusedToo) {
      ASSERT_NE(test.context.composition, nullptr);
      EXPECT_FALSE(test.TestKey(VK_ESCAPE));
    }
    if (reason == Case::EndDropped) {
      // The next bracket ends it first, and is then typed at the caret it left.
      ASSERT_NE(test.context.composition, nullptr);
      EXPECT_TRUE(bracket.Press());
      expected = L"今日は明日「」の天気";
    }
    EXPECT_EQ(*test.text, expected);
    EXPECT_EQ(test.context.composition, nullptr);
    if (reason == Case::Refused) {
      test.context.refuse_composition = false;
      EXPECT_TRUE(bracket.Press());
      EXPECT_EQ(*test.text, L"今日は「明日」の天気");
    }
  }
}

// What comes in while the application grants the first session ends the
// composition there, so the second one writes nothing into a text left behind.
TEST(ProofreadReconversionTest, WrapIsGivenUpForWhatComesBetweenItsSessions) {
  enum class Between { Focus, ThreadFocus, Pop, Deactivate, OtherKey, Select };
  for (const auto between : {Between::Focus, Between::ThreadFocus, Between::Pop,
                             Between::Deactivate, Between::OtherKey, Between::Select}) {
    SCOPED_TRACE(static_cast<int>(between));
    ProofreadReconversion test;
    WrapsSelection bracket(test);
    test.context.page_caret = 0;
    ASSERT_EQ(test.Select(false), SelectResult::Ok);
    int locks = 0;
    std::function<void()> interrupt = [&] {
      if (++locks == 1) {
        test.context.after_lock = interrupt;
        return;
      }
      ASSERT_NE(test.context.composition, nullptr);
      switch (between) {
        case Between::Focus:
          EXPECT_EQ(test.service.OnSetFocus(FALSE), S_OK);
          break;
        case Between::ThreadFocus:
          EXPECT_EQ(test.service.OnKillThreadFocus(), S_OK);
          break;
        case Between::Pop:
          EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK);
          break;
        case Between::Deactivate:
          EXPECT_EQ(test.service.Deactivate(), S_OK);
          break;
        case Between::OtherKey:
          EXPECT_FALSE(test.TestKey(VK_LEFT));
          break;
        case Between::Select:
          EXPECT_EQ(test.Select({0, 2, false, {}}), SelectResult::Ok);
          break;
      }
      EXPECT_EQ(test.context.composition, nullptr);
    };
    test.context.after_lock = interrupt;
    EXPECT_TRUE(test.Key(VK_OEM_4));
    EXPECT_EQ(locks, 2);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
    EXPECT_EQ(test.context.composition, nullptr);
    const auto* selected = static_cast<TestRange*>(test.context.selection);
    EXPECT_EQ(selected->start(), between == Between::Select ? 0u : 5u);
    EXPECT_EQ(selected->end(), between == Between::Select ? 2u : 5u);
  }
}

// The same holds where the application refuses to end the composition just then
// but grants the second session: the wrap is given up, not written late.
TEST(ProofreadReconversionTest, WrapIsGivenUpAlsoWhereItsEndIsRefusedBetweenItsSessions) {
  enum class Between { Focus, ThreadFocus, OtherKey };
  for (const auto between : {Between::Focus, Between::ThreadFocus, Between::OtherKey}) {
    SCOPED_TRACE(static_cast<int>(between));
    ProofreadReconversion test;
    WrapsSelection bracket(test);
    test.context.page_caret = 0;
    ASSERT_EQ(test.Select(false), SelectResult::Ok);
    int locks = 0;
    std::function<void()> interrupt = [&] {
      if (++locks == 1) {
        test.context.after_lock = interrupt;
        return;
      }
      ASSERT_NE(test.context.composition, nullptr);
      test.context.refused_requests = 100;
      if (between == Between::Focus) {
        EXPECT_EQ(test.service.OnSetFocus(FALSE), S_OK);
      } else if (between == Between::ThreadFocus) {
        EXPECT_EQ(test.service.OnKillThreadFocus(), S_OK);
      } else {
        EXPECT_FALSE(test.TestKey(VK_LEFT));
      }
      EXPECT_LT(test.context.refused_requests, 100);
      EXPECT_NE(test.context.composition, nullptr);
      test.context.refused_requests = 0;
    };
    test.context.after_lock = interrupt;
    EXPECT_TRUE(test.Key(VK_OEM_4));
    EXPECT_EQ(locks, 2);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
    EXPECT_EQ(test.context.composition, nullptr);
  }
}

// A range the user selected, and the placed one's twin in another document, are
// wrapped in one session as before.
TEST(ProofreadReconversionTest, BracketOnOtherSelectionsUsesNoComposition) {
  ProofreadReconversion test(L"明日は明日の天気");
  WrapsSelection bracket(test);
  ASSERT_EQ(test.Select(false), SelectResult::Ok);
  TestRange chosen(&test.context, test.text, 0, 2);
  test.context.selection = &chosen;
  EXPECT_TRUE(bracket.Press());
  EXPECT_EQ(*test.text, L"「明日」は明日の天気");
  EXPECT_EQ(test.context.compositions_started, 0);

  ASSERT_TRUE(test.service.has_proofread_selection_for_test());
  Microsoft::WRL::ComPtr<TestContext> other;
  other.Attach(new TestContext(true));
  other->selectable = true;
  other->composable = true;
  auto text = std::make_shared<std::wstring>(L"明日は明日の天気");
  TestRange twin(other.Get(), text, 3, 5);
  other->selection = &twin;
  EXPECT_TRUE(bracket.Press(other.Get()));
  EXPECT_EQ(*text, L"明日は「明日」の天気");
  EXPECT_EQ(other->compositions_started, 0);
}

// While the application holds the end of a mark back, no wrap starts a second
// composition over it. Once it ended, its caret takes the bracket as any does.
TEST(ProofreadReconversionTest, BracketDoesNotComposeOverAMarkStillToEnd) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  ASSERT_NE(test.context.composition, nullptr);
  // Two tries to end it for Esc, then the bracket's probe's and the key's.
  test.context.refused_requests = 4;
  EXPECT_FALSE(test.TestKey(VK_ESCAPE));
  EXPECT_EQ(test.context.refused_requests, 2);
  EXPECT_TRUE(bracket.Press());
  EXPECT_EQ(test.context.refused_requests, 0);
  EXPECT_EQ(*test.text, L"今日は明日の天気");
  EXPECT_NE(test.context.composition, nullptr);
  EXPECT_EQ(test.context.compositions_started, 1);
  EXPECT_TRUE(bracket.Press());
  EXPECT_EQ(*test.text, L"今日は明日「」の天気");
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(test.context.compositions_started, 1);
}

// A mark another document refuses to end holds the wrap back as well, but only
// until that document is closed: no lock comes from it any more.
TEST(ProofreadReconversionTest, ClosedDocumentsMarkHoldsNoWrapBack) {
  Microsoft::WRL::ComPtr<TestContext> other;
  other.Attach(new TestContext(true));
  other->selectable = true;
  other->composable = true;
  auto text = std::make_shared<std::wstring>(L"今日は明日の天気");
  TestRange window(other.Get(), text, 0, text->size());
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  ASSERT_NE(test.context.composition, nullptr);
  test.context.refused_requests = 1000;
  test.service.set_text_edit_context_for_test(other.Get());
  test.service.begin_proofread_session_for_test(other.Get(), &window, *text);
  ASSERT_EQ(test.Select(false), SelectResult::Ok);
  EXPECT_TRUE(bracket.Press(other.Get()));
  EXPECT_EQ(*text, L"今日は明日の天気");
  EXPECT_EQ(other->compositions_started, 0);

  EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK);
  EXPECT_TRUE(bracket.Press(other.Get()));
  EXPECT_EQ(*text, L"今日は「明日」の天気");
  EXPECT_EQ(other->composition, nullptr);
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

// The brackets that replace a selection instead of wrapping it.
struct ReplacingBracket {
  WPARAM key;
  bool wrap;
  wchar_t written;
};
constexpr ReplacingBracket kReplacingBrackets[] = {
    {VK_OEM_4, false, L'「'}, {VK_OEM_6, false, L'」'}, {VK_OEM_6, true, L'」'}};

// DEV-2969: a bracket that does not wrap replaces the range the select placed,
// and does not go in at the page's caret.
TEST(ProofreadReconversionTest, UnwrappedBracketReplacesThePlacedRangeWhereverThePagesCaretIs) {
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    for (const auto page_caret : {std::optional<size_t>{}, std::optional<size_t>{0},
                                  std::optional<size_t>{4}, std::optional<size_t>{8}}) {
      for (const bool candidates : {false, true}) {
        SCOPED_TRACE(::testing::Message()
                     << key << (wrap ? " wrap" : "") << " caret "
                     << (page_caret ? int(*page_caret) : -1) << (candidates ? " candidates" : ""));
        ProofreadReconversion test;
        WrapsSelection bracket(test, wrap);
        test.context.page_caret = page_caret;
        if (candidates) {
          test.OpenCandidates();
        } else {
          ASSERT_EQ(test.Select(false), SelectResult::Ok);
        }
        EXPECT_TRUE(bracket.Press(nullptr, key));
        EXPECT_EQ(*test.text, std::wstring(L"今日は") + written + L"の天気");
        EXPECT_EQ(test.context.composition, nullptr);
        EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
        EXPECT_TRUE(test.service.active_context_is_for_test(&test.context));
        const auto* selected = static_cast<TestRange*>(test.context.selection);
        EXPECT_EQ(selected->start(), 4u);
        EXPECT_EQ(selected->end(), 4u);
      }
    }
  }
}

// A refused read of the selection costs the placed range no text: the write
// finds the range itself, and a bracket set to wrap still wraps it.
TEST(ProofreadReconversionTest, RefusedHintStillWrapsThePlacedRange) {
  for (const bool candidates : {false, true}) {
    SCOPED_TRACE(candidates ? "candidates" : "range alone");
    ProofreadReconversion test;
    WrapsSelection bracket(test);
    test.context.page_caret = 0;
    if (candidates) {
      test.OpenCandidates();
    } else {
      ASSERT_EQ(test.Select(false), SelectResult::Ok);
    }
    EXPECT_TRUE(test.TestKey(VK_OEM_4));
    test.context.refused_requests = 1;
    EXPECT_TRUE(test.Key(VK_OEM_4));
    EXPECT_EQ(test.context.refused_requests, 0);
    EXPECT_EQ(*test.text, L"今日は「明日」の天気");
    EXPECT_EQ(test.context.composition, nullptr);
  }
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    SCOPED_TRACE(::testing::Message() << key << (wrap ? " wrap" : ""));
    ProofreadReconversion test;
    WrapsSelection bracket(test, wrap);
    test.context.page_caret = 0;
    ASSERT_EQ(test.Select(false), SelectResult::Ok);
    test.context.refused_requests = 1;
    EXPECT_TRUE(test.Key(key));
    EXPECT_EQ(*test.text, std::wstring(L"今日は") + written + L"の天気");
  }
  // The user's own selection keeps the literal of bracket-pairing-spec §4.8.
  ProofreadReconversion test(L"明日は明日の天気");
  WrapsSelection bracket(test);
  ASSERT_EQ(test.Select(false), SelectResult::Ok);
  TestRange chosen(&test.context, test.text, 0, 2);
  test.context.selection = &chosen;
  test.context.refused_requests = 1;
  EXPECT_TRUE(test.Key(VK_OEM_4));
  EXPECT_EQ(*test.text, L"「は明日の天気");
  EXPECT_EQ(test.context.compositions_started, 0);
}

// What the user selected is replaced in one session without a composition.
TEST(ProofreadReconversionTest, UnwrappedBracketOnOtherSelectionsUsesNoComposition) {
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    SCOPED_TRACE(::testing::Message() << key << (wrap ? " wrap" : ""));
    ProofreadReconversion test(L"明日は明日の天気");
    WrapsSelection bracket(test, wrap);
    ASSERT_EQ(test.Select(false), SelectResult::Ok);
    TestRange chosen(&test.context, test.text, 0, 2);
    test.context.selection = &chosen;
    EXPECT_TRUE(bracket.Press(nullptr, key));
    EXPECT_EQ(*test.text, written + std::wstring(L"は明日の天気"));
    EXPECT_EQ(test.context.compositions_started, 0);
  }
}

// A mark ends before such a bracket, which is then typed at the caret it left.
TEST(ProofreadReconversionTest, UnwrappedBracketGoesInBehindTheMarkedRange) {
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    for (const bool candidates : {false, true}) {
      SCOPED_TRACE(::testing::Message()
                   << key << (wrap ? " wrap" : "") << (candidates ? " candidates" : ""));
      ProofreadReconversion test;
      test.RunInChromium();
      WrapsSelection bracket(test, wrap);
      if (candidates) {
        test.OpenCandidates();
      } else {
        ASSERT_EQ(test.Select(), SelectResult::Ok);
      }
      ASSERT_NE(test.context.composition, nullptr);
      EXPECT_TRUE(bracket.Press(nullptr, key));
      EXPECT_EQ(*test.text, key == VK_OEM_4 ? L"今日は明日「」の天気" : L"今日は明日」の天気");
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_EQ(test.context.compositions_started, 1);
    }
  }
}

// What may come in while an application grants one of a key's sessions.
enum class Meanwhile {
  Focus,
  ThreadFocus,
  Pop,
  Deactivate,
  OtherKey,
  Alphanumeric,
  Off,
  Select,
  Terminated,
  Changed
};
constexpr Meanwhile kMeanwhile[] = {
    Meanwhile::Focus,      Meanwhile::ThreadFocus,  Meanwhile::Pop, Meanwhile::Deactivate,
    Meanwhile::OtherKey,   Meanwhile::Alphanumeric, Meanwhile::Off, Meanwhile::Select,
    Meanwhile::Terminated, Meanwhile::Changed};

void Happen(ProofreadReconversion& test, Meanwhile what) {
  switch (what) {
    case Meanwhile::Focus:
      EXPECT_EQ(test.service.OnSetFocus(FALSE), S_OK);
      break;
    case Meanwhile::ThreadFocus:
      EXPECT_EQ(test.service.OnKillThreadFocus(), S_OK);
      break;
    case Meanwhile::Pop:
      EXPECT_EQ(test.service.OnPopContext(&test.context), S_OK);
      break;
    case Meanwhile::Deactivate:
      EXPECT_EQ(test.service.Deactivate(), S_OK);
      break;
    case Meanwhile::OtherKey:
      EXPECT_FALSE(test.TestKey(VK_LEFT));
      break;
    case Meanwhile::Alphanumeric:
      EXPECT_TRUE(test.Key(VK_OEM_ATTN));
      break;
    case Meanwhile::Off:
      // No thread manager here takes the off state, but the key ends the mark.
      (void)test.Key(VK_IME_OFF);
      break;
    case Meanwhile::Select:
      EXPECT_EQ(test.Select({0, 2, false, {}}), SelectResult::Ok);
      break;
    case Meanwhile::Terminated:
      (void)test.context.composition_sink->OnCompositionTerminated(1, test.context.composition);
      test.context.composition = nullptr;
      break;
    case Meanwhile::Changed:
      (*test.text)[3] = L'昨';
      break;
  }
}

// As with a wrap, what comes in between the two sessions gives the replacement
// up: the text is as it was and no composition is left.
TEST(ProofreadReconversionTest, ReplacementByABracketIsGivenUpForWhatComesBetween) {
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    for (const auto what : kMeanwhile) {
      SCOPED_TRACE(::testing::Message()
                   << key << (wrap ? " wrap" : "") << " between " << static_cast<int>(what));
      ProofreadReconversion test;
      WrapsSelection bracket(test, wrap);
      test.context.page_caret = 0;
      ASSERT_EQ(test.Select(false), SelectResult::Ok);
      // The key's read session comes first, then the one that composes.
      test.context.after_lock = [&] {
        test.context.after_lock = [&] {
          ASSERT_NE(test.context.composition, nullptr);
          Happen(test, what);
        };
      };
      EXPECT_TRUE(test.Key(key));
      EXPECT_FALSE(test.context.after_lock);
      EXPECT_EQ(*test.text, what == Meanwhile::Changed ? L"今日は昨日の天気" : L"今日は明日の天気");
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_EQ(test.context.compositions_started, 1);
    }
  }
}

// Nor does an application that refuses, queues or loses the sessions leave
// anything behind once it grants a lock again.
TEST(ProofreadReconversionTest, UnfinishedReplacementByABracketLeavesNoComposition) {
  enum class Case { NotComposed, NoSecondLock, EndRefusedToo, EndRunsLater, EndDropped };
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    for (const auto reason : {Case::NotComposed, Case::NoSecondLock, Case::EndRefusedToo,
                              Case::EndRunsLater, Case::EndDropped}) {
      SCOPED_TRACE(::testing::Message()
                   << key << (wrap ? " wrap" : "") << " case " << static_cast<int>(reason));
      ProofreadReconversion test;
      WrapsSelection bracket(test, wrap);
      test.context.page_caret = 0;
      ASSERT_EQ(test.Select(false), SelectResult::Ok);
      test.context.refuse_composition = reason == Case::NotComposed;
      test.context.after_lock = [&] {
        if (reason == Case::NotComposed) return;
        test.context.after_lock = [&] {
          if (reason == Case::NoSecondLock || reason == Case::EndRefusedToo)
            test.context.refused_requests = reason == Case::EndRefusedToo ? 2 : 1;
          else
            test.context.refuse_sync = true;
        };
      };
      EXPECT_TRUE(test.Key(key));
      EXPECT_EQ(*test.text, L"今日は明日の天気");
      EXPECT_FALSE(test.service.has_active_context_for_test());
      const bool held = reason == Case::EndRefusedToo || reason == Case::EndRunsLater ||
                        reason == Case::EndDropped;
      EXPECT_EQ(test.context.composition != nullptr, held);
      test.context.refuse_sync = false;
      test.context.refuse_composition = false;
      if (reason == Case::EndRunsLater || reason == Case::EndDropped)
        test.context.RunDeferred(reason == Case::EndRunsLater);
      // The next one replaces the range where it is still selected, and goes in
      // at the caret the ended composition left otherwise.
      EXPECT_TRUE(bracket.Press(nullptr, key));
      const std::wstring typed = key == VK_OEM_4 ? L"「」" : L"」";
      EXPECT_EQ(*test.text, reason == Case::NotComposed
                                ? std::wstring(L"今日は") + written + L"の天気"
                                : L"今日は明日" + typed + L"の天気");
      EXPECT_EQ(test.context.composition, nullptr);
    }
  }
}

// While a mark is still to end, such a bracket does not write over its range:
// it tries the end again, and does nothing where that is refused.
TEST(ProofreadReconversionTest, UnwrappedBracketKeepsARangeWhoseMarkIsStillToEnd) {
  for (const auto& [key, wrap, written] : kReplacingBrackets) {
    for (const bool queued : {false, true}) {
      SCOPED_TRACE(::testing::Message()
                   << key << (wrap ? " wrap" : "") << (queued ? " queued" : " refused"));
      ProofreadReconversion test;
      test.RunInChromium();
      WrapsSelection bracket(test, wrap);
      ASSERT_EQ(test.Select(), SelectResult::Ok);
      test.context.refuse_sync = queued;
      test.context.refused_requests = queued ? 0 : 4;  // Two tries for Esc, one of each callback.
      EXPECT_FALSE(test.TestKey(VK_ESCAPE));
      ASSERT_NE(test.context.composition, nullptr);
      test.context.refuse_sync = false;
      if (!queued) {
        EXPECT_TRUE(bracket.Press(nullptr, key));
        EXPECT_EQ(test.context.refused_requests, 0);
        EXPECT_EQ(*test.text, L"今日は明日の天気");
        EXPECT_NE(test.context.composition, nullptr);
      }
      EXPECT_TRUE(bracket.Press(nullptr, key));
      const std::wstring expected =
          key == VK_OEM_4 ? L"今日は明日「」の天気" : L"今日は明日」の天気";
      EXPECT_EQ(*test.text, expected);
      EXPECT_EQ(test.context.composition, nullptr);
      test.context.RunDeferred();
      EXPECT_EQ(*test.text, expected);
      EXPECT_EQ(test.context.compositions_started, 1);
    }
  }
}

// What a bracket wrote leaves nothing of the range to the keys after it.
struct WrittenRange {
  const char* name;
  bool marked;
  WPARAM key;
  std::wstring text;
};
void ExpectNothingTakesUpTheRange(const WrittenRange& written) {
  enum class Then { NonConvert, Convert, Prompt };
  for (const auto then : {Then::NonConvert, Then::Convert, Then::Prompt}) {
    SCOPED_TRACE(::testing::Message() << written.name << " then " << static_cast<int>(then));
    const azookey::tsf::ScopedFocusClassificationForTest focus(
        azookey::tsf::InputScopeClass::Normal);
    ProofreadReconversion test(L"今日はあしたの天気");
    if (written.marked) test.RunInChromium();
    test.context.page_caret = 0;
    test.AllowPrompt();
    {
      WrapsSelection bracket(test);
      ASSERT_EQ(test.Select({3, 3, written.marked, {}}), SelectResult::Ok);
      ASSERT_EQ(test.context.composition != nullptr, written.marked);
      EXPECT_TRUE(bracket.Press(nullptr, written.key));
    }
    ASSERT_EQ(*test.text, written.text);
    EXPECT_FALSE(test.service.has_character_form_state_for_test());
    KeyboardStateGuard keyboard_state;
    if (then == Then::NonConvert) {
      (void)test.PressNonConvert();
    } else if (then == Then::Convert) {
      (void)test.Key(VK_CONVERT);
      // The word behind the caret, as anywhere.
      EXPECT_EQ(test.service.pending_reconversion_surface_for_test(), "の天気");
    } else {
      ASSERT_TRUE(test.service.create_candidate_window_for_test());
      test.DoubleTapAlnum();
      EXPECT_EQ(test.service.magic_conversion_selection_for_test(), L"");
    }
    EXPECT_EQ(*test.text, written.text);
    EXPECT_EQ(test.context.composition, nullptr);
  }
}
TEST(ProofreadReconversionTest, BracketOverAnUnmarkedRangeLeavesNoneToTakeUp) {
  ExpectNothingTakesUpTheRange({"wrap", false, VK_OEM_4, L"今日は「あした」の天気"});
  ExpectNothingTakesUpTheRange({"replace", false, VK_OEM_6, L"今日は」の天気"});
}

// DEV-2970: over a mark an opening bracket wraps the range in the composition
// that stands, whether its candidates are open, awaited or still to be asked for.
TEST(ProofreadReconversionTest, BracketWrapsTheMarkedRangeInItsComposition) {
  enum class Candidates { Unasked, Awaited, Queued, Open };
  for (const size_t page_caret : {size_t{0}, size_t{4}, size_t{8}}) {
    for (const auto candidates :
         {Candidates::Unasked, Candidates::Awaited, Candidates::Queued, Candidates::Open}) {
      for (const bool probed : {true, false}) {
        SCOPED_TRACE(::testing::Message()
                     << "caret " << page_caret << " candidates " << static_cast<int>(candidates)
                     << (probed ? "" : " unprobed"));
        ProofreadReconversion test;
        test.RunInChromium(page_caret);
        WrapsSelection bracket(test);
        if (candidates == Candidates::Open) {
          test.OpenCandidates();
          EXPECT_TRUE(test.Key(VK_DOWN));  // A highlighted candidate is not chosen.
        } else {
          ASSERT_EQ(test.Select(), SelectResult::Ok);
          if (candidates != Candidates::Unasked) {
            test.service.run_pending_proofread_reconversion_for_test();
            ASSERT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
          }
          if (candidates == Candidates::Queued) {
            // The answer is here, but the session that opens it still waits.
            test.context.refuse_sync = true;
            test.service.deliver_reconversion_result_for_test({L"あした", L"明晩"});
            test.context.refuse_sync = false;
            ASSERT_EQ(test.context.deferred.size(), 1u);
          }
        }
        const uint64_t asked = test.service.reconversion_generation_for_test();
        ASSERT_NE(test.context.composition, nullptr);
        EXPECT_TRUE(probed ? bracket.Press() : test.Key(VK_OEM_4) != FALSE);
        EXPECT_EQ(*test.text, L"今日は「明日」の天気");
        EXPECT_EQ(test.context.composition, nullptr);
        EXPECT_EQ(test.context.compositions_started, 1);
        EXPECT_EQ(test.context.page_caret, 7u);
        const auto* selected = static_cast<TestRange*>(test.context.selection);
        EXPECT_EQ(selected->start(), 7u);
        EXPECT_EQ(selected->end(), 7u);
        EXPECT_TRUE(test.service.active_context_is_for_test(&test.context));
        // Neither what was queued nor a late answer opens anything now.
        EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
        EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
        test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
        test.service.run_pending_proofread_reconversion_for_test();
        test.service.deliver_reconversion_result_for_test({L"あした", L"明晩"}, {},
                                                          std::pair{asked, L"明日"});
        test.context.RunDeferred();
        EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
        EXPECT_EQ(*test.text, L"今日は「明日」の天気");
      }
    }
  }
}

// What comes in while the key's sessions read the selection leaves the marked
// text as it is, and no composition over it.
TEST(ProofreadReconversionTest, MarkedWrapIsGivenUpForWhatComesBetween) {
  // The read that keeps the mark, then the hint's, with the candidates open or not.
  for (const auto& [at_lock, candidates] :
       {std::pair{1, false}, std::pair{2, false}, std::pair{1, true}, std::pair{2, true}}) {
    for (const auto what : kMeanwhile) {
      SCOPED_TRACE(::testing::Message() << "lock " << at_lock << (candidates ? " candidates " : " ")
                                        << static_cast<int>(what));
      ProofreadReconversion test;
      test.RunInChromium();
      WrapsSelection bracket(test);
      if (candidates) {
        test.OpenCandidates();
      } else {
        ASSERT_EQ(test.Select(), SelectResult::Ok);
      }
      ASSERT_NE(test.context.composition, nullptr);
      int locks = 0;
      std::function<void()> interrupt = [&] {
        if (++locks < at_lock)
          test.context.after_lock = interrupt;
        else
          Happen(test, what);
      };
      test.context.after_lock = interrupt;
      EXPECT_TRUE(test.Key(VK_OEM_4));
      EXPECT_FALSE(test.context.after_lock);
      const std::wstring expected =
          what == Meanwhile::Changed ? L"今日は昨日の天気" : L"今日は明日の天気";
      EXPECT_EQ(*test.text, expected);
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
      const auto* selected = static_cast<TestRange*>(test.context.selection);
      if (what == Meanwhile::Select) {
        EXPECT_EQ(selected->start(), 0u);
        EXPECT_EQ(selected->end(), 2u);
      }
    }
  }
}

// Nor is it wrapped where the application refuses to end the mark just then.
TEST(ProofreadReconversionTest, MarkedWrapIsGivenUpAlsoWhereItsEndIsRefusedBetween) {
  for (const int at_lock : {1, 2}) {
    for (const auto what : {Meanwhile::Focus, Meanwhile::ThreadFocus, Meanwhile::OtherKey}) {
      SCOPED_TRACE(::testing::Message() << "lock " << at_lock << " " << static_cast<int>(what));
      ProofreadReconversion test;
      test.RunInChromium();
      WrapsSelection bracket(test);
      ASSERT_EQ(test.Select(), SelectResult::Ok);
      int locks = 0;
      std::function<void()> interrupt = [&] {
        if (++locks < at_lock) {
          test.context.after_lock = interrupt;
          return;
        }
        test.context.refused_requests = 100;
        Happen(test, what);
        EXPECT_LT(test.context.refused_requests, 100);
        EXPECT_NE(test.context.composition, nullptr);
        test.context.refused_requests = 0;
      };
      test.context.after_lock = interrupt;
      EXPECT_TRUE(test.Key(VK_OEM_4));
      EXPECT_EQ(*test.text, L"今日は明日の天気");
      EXPECT_EQ(test.context.composition, nullptr);
    }
  }
}

// However many sessions the application refuses, the marked text is wrapped or
// as it was, and the next key at the latest ends the composition.
TEST(ProofreadReconversionTest, RefusedSessionsWrapTheMarkedRangeOrLeaveIt) {
  // Refused in turn: the probe's read, the key's, the hint's, the write, the end.
  for (const int refused : {1, 2, 3, 4, 5}) {
    SCOPED_TRACE(refused);
    ProofreadReconversion test;
    test.RunInChromium();
    WrapsSelection bracket(test);
    test.OpenCandidates();
    test.context.refused_requests = refused;
    EXPECT_TRUE(bracket.Press());
    EXPECT_EQ(test.context.refused_requests, 0);
    const std::wstring expected = refused < 3 ? L"今日は「明日」の天気" : L"今日は明日の天気";
    EXPECT_EQ(*test.text, expected);
    EXPECT_EQ(test.context.composition != nullptr, refused == 5);
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_FALSE(test.TestKey(VK_ESCAPE));
    EXPECT_EQ(*test.text, expected);
    EXPECT_EQ(test.context.composition, nullptr);
  }
}

// An application that grants no lock inside the key queues the end, and may
// lose it. The next bracket is typed at the caret that end leaves.
TEST(ProofreadReconversionTest, QueuedEndOfAGivenUpMarkedWrapKeepsTheText) {
  for (const bool run : {true, false}) {
    SCOPED_TRACE(run ? "run" : "lost");
    ProofreadReconversion test;
    test.RunInChromium();
    WrapsSelection bracket(test);
    test.OpenCandidates();
    test.context.refuse_sync = true;
    EXPECT_TRUE(bracket.Press());
    EXPECT_EQ(*test.text, L"今日は明日の天気");
    EXPECT_NE(test.context.composition, nullptr);
    test.context.refuse_sync = false;
    test.context.RunDeferred(run);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
    EXPECT_EQ(test.context.composition == nullptr, run);
    EXPECT_TRUE(bracket.Press());
    EXPECT_EQ(*test.text, L"今日は明日「」の天気");
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(test.context.compositions_started, 1);
  }
}

// Once the selection left the marked range, the mark ends first and the bracket
// is for what is selected now.
TEST(ProofreadReconversionTest, BracketAfterTheSelectionLeftTheMarkIsForTheNewOne) {
  for (const bool caret : {false, true}) {
    for (const bool candidates : {false, true}) {
      SCOPED_TRACE(::testing::Message()
                   << (caret ? "caret" : "range") << (candidates ? " candidates" : ""));
      ProofreadReconversion test;
      test.RunInChromium();
      WrapsSelection bracket(test);
      if (candidates) {
        test.OpenCandidates();
      } else {
        ASSERT_EQ(test.Select(), SelectResult::Ok);
      }
      // The user's selection is the page's too, so text goes in where it is.
      test.context.page_caret.reset();
      TestRange chosen(&test.context, test.text, caret ? 2 : 0, 2);
      test.context.selection = &chosen;
      BOOL eaten = FALSE;
      EXPECT_EQ(test.service.OnTestKeyDown(&test.context, VK_OEM_4, 0, &eaten), S_OK);
      EXPECT_TRUE(eaten);
      EXPECT_EQ(test.context.composition, nullptr);
      EXPECT_EQ(test.context.selection, &chosen);
      EXPECT_TRUE(test.Key(VK_OEM_4));
      EXPECT_EQ(*test.text, caret ? L"今日「」は明日の天気" : L"「今日」は明日の天気");
      EXPECT_EQ(test.context.compositions_started, 1);
    }
  }
}

// A choice still queued in the mark is dropped by the bracket, as by any key.
TEST(ProofreadReconversionTest, BracketDropsAChoiceQueuedInTheMark) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  test.OpenCandidates();
  test.context.refuse_sync = true;
  EXPECT_TRUE(test.Key(VK_RETURN));
  ASSERT_EQ(test.context.deferred.size(), 1u);
  test.context.refuse_sync = false;
  EXPECT_TRUE(bracket.Press());
  EXPECT_EQ(*test.text, L"今日は明日「」の天気");
  test.context.RunDeferred();
  EXPECT_EQ(*test.text, L"今日は明日「」の天気");
  EXPECT_EQ(test.context.composition, nullptr);
}

// The probe alone keeps the mark, for the key it claimed. One the application
// never delivers leaves it to the next key.
TEST(ProofreadReconversionTest, ProbedBracketKeepsTheMarkOnlyForItsKey) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  test.OpenCandidates();
  EXPECT_TRUE(test.TestKey(VK_OEM_4));
  EXPECT_NE(test.context.composition, nullptr);
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  EXPECT_FALSE(test.TestKey(VK_LEFT));
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

// The probe before the select's candidates are asked for drops them as well.
TEST(ProofreadReconversionTest, ProbedBracketOpensNoCandidatesInTheKeptMark) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした"});
  ASSERT_EQ(test.Select(), SelectResult::Ok);
  ASSERT_TRUE(test.service.has_pending_proofread_reconversion_for_test());
  EXPECT_TRUE(test.TestKey(VK_OEM_4));
  EXPECT_NE(test.context.composition, nullptr);
  test.service.run_pending_proofread_reconversion_for_test();
  EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  EXPECT_TRUE(test.Key(VK_OEM_4));
  EXPECT_EQ(*test.text, L"今日は「明日」の天気");
  EXPECT_EQ(test.context.composition, nullptr);
}

// A selection that left unseen, its read refused, is found by the write.
TEST(ProofreadReconversionTest, MarkedWrapLeavesASelectionThatLeftUnseen) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  test.OpenCandidates();
  EXPECT_TRUE(test.TestKey(VK_OEM_4));
  test.context.page_caret.reset();
  TestRange chosen(&test.context, test.text, 0, 2);
  test.context.selection = &chosen;
  test.context.refused_requests = 1;
  EXPECT_TRUE(test.Key(VK_OEM_4));
  EXPECT_EQ(test.context.refused_requests, 0);
  EXPECT_EQ(*test.text, L"今日は明日の天気");
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(test.context.selection, &chosen);
}

// A full-width space whose lock was not granted is inserted before the key, and
// must not replace the range of a mark kept for it.
TEST(ProofreadReconversionTest, SpaceStillToInsertEndsTheMarkBeforeTheBracket) {
  for (const bool probed : {true, false}) {
    SCOPED_TRACE(probed ? "probed" : "unprobed");
    ProofreadReconversion test;
    test.RunInChromium();
    test.context.page_caret.reset();
    WrapsSelection bracket(test);
    test.service.set_full_width_space_for_test(true);
    test.context.refuse_sync = true;
    (void)test.Key(VK_SPACE);
    test.context.refuse_sync = false;
    ASSERT_TRUE(test.service.full_width_space_waits_for_retry_for_test());
    ASSERT_EQ(test.Select(), SelectResult::Ok);
    ASSERT_NE(test.context.composition, nullptr);
    EXPECT_TRUE(probed ? bracket.Press() : test.Key(VK_OEM_4) != FALSE);
    EXPECT_EQ(*test.text, L"今日は明日　「」の天気");
    EXPECT_EQ(test.context.composition, nullptr);
  }
}

// Where brackets do not pair, the key is input and must not find the mark.
TEST(ProofreadReconversionTest, KeyThatPairsNoBracketsEndsTheMark) {
  for (const bool in_app : {false, true}) {
    SCOPED_TRACE(in_app ? "not in this application" : "nowhere");
    ProofreadReconversion test;
    test.RunInChromium();
    WrapsSelection bracket(test);
    test.OpenCandidates();
    if (in_app) {
      test.service.set_foreground_app_for_test({});
    } else {
      azookey::core::BracketSettings settings;
      settings.pairing.enabled = false;
      settings.pairing.wrap_selection = true;
      test.service.set_bracket_settings_for_test(settings);
    }
    (void)test.TestKey(VK_OEM_4);
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(*test.text, L"今日は明日の天気");
  }
}

// Nor must the emoji search, which takes its colon before the brackets do.
TEST(ProofreadReconversionTest, ColonThatStartsTheEmojiSearchEndsTheMark) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  azookey::tsf::testing::SetTranslateBracketCharacterForTest(
      [](WPARAM, LPARAM) -> std::optional<WCHAR> { return L':'; });
  auto table = std::make_shared<azookey::core::BracketTable>();
  table->pairs = {{U':', U';'}, {U'：', U'；'}};
  azookey::core::BracketSettings settings;
  settings.pairing.enabled = true;
  settings.pairing.wrap_selection = true;
  settings.table = table;
  test.service.set_bracket_settings_for_test(settings);
  for (const bool emoji : {false, true}) {
    SCOPED_TRACE(emoji ? "emoji" : "bracket");
    test.service.set_emoji_rewriter_for_test(emoji);
    test.OpenCandidates();
    EXPECT_TRUE(test.TestKey(VK_OEM_1));
    EXPECT_EQ(test.context.composition == nullptr, emoji);
  }
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

// Settings that change once the mark is kept for the bracket start no input, nor
// the emoji search, over it.
TEST(ProofreadReconversionTest, SettingsChangedAfterTheMarkIsKeptStartNoInputOverIt) {
  for (const bool emoji : {false, true}) {
    SCOPED_TRACE(emoji ? "emoji search on" : "brackets off");
    ProofreadReconversion test;
    test.RunInChromium();
    WrapsSelection bracket(test);
    azookey::tsf::testing::SetTranslateBracketCharacterForTest(
        [](WPARAM, LPARAM) -> std::optional<WCHAR> { return L':'; });
    auto table = std::make_shared<azookey::core::BracketTable>();
    table->pairs = {{U':', U';'}, {U'：', U'；'}};
    azookey::core::BracketSettings settings;
    settings.pairing.enabled = true;
    settings.pairing.wrap_selection = true;
    settings.table = table;
    test.service.set_bracket_settings_for_test(settings);
    test.service.set_emoji_rewriter_for_test(false);
    ASSERT_EQ(test.Select(), SelectResult::Ok);
    ASSERT_NE(test.context.composition, nullptr);
    // The key's first session is the read that keeps the mark.
    test.context.after_lock = [&] {
      if (emoji) {
        test.service.set_emoji_rewriter_for_test(true);
      } else {
        settings.pairing.enabled = false;
        test.service.set_bracket_settings_for_test(settings);
      }
    };
    EXPECT_TRUE(test.Key(VK_OEM_1));
    EXPECT_FALSE(test.context.after_lock);
    EXPECT_EQ(*test.text, emoji ? L"今日は:明日;の天気" : L"今日は明日の天気");
    EXPECT_EQ(test.context.composition, nullptr);
    EXPECT_EQ(test.context.compositions_started, 1);
  }
}

// The kana table's 「 wraps too, on a layout that gives its key no bracket.
TEST(ProofreadReconversionTest, KanaBracketWrapsTheMarkedRange) {
  ProofreadReconversion test;
  test.RunInChromium();
  WrapsSelection bracket(test);
  azookey::tsf::testing::SetTranslateBracketCharacterForTest(
      [](WPARAM, LPARAM) -> std::optional<WCHAR> { return std::nullopt; });
  test.service.set_input_style_for_test(azookey::tsf::TipInputStyle::KanaJis);
  test.OpenCandidates();
  KeyboardStateGuard keyboard_state;
  keyboard_state.SetDown(VK_SHIFT, true);
  constexpr LPARAM kBracketKey = 1 | (0x1B << 16);
  BOOL tested = FALSE;
  BOOL eaten = FALSE;
  EXPECT_EQ(test.service.OnTestKeyDown(&test.context, VK_OEM_4, kBracketKey, &tested), S_OK);
  EXPECT_EQ(test.service.OnKeyDown(&test.context, VK_OEM_4, kBracketKey, &eaten), S_OK);
  EXPECT_TRUE(tested && eaten);
  EXPECT_EQ(*test.text, L"今日は「明日」の天気");
  EXPECT_EQ(test.context.composition, nullptr);
  EXPECT_EQ(test.context.compositions_started, 1);
}

TEST(ProofreadReconversionTest, BracketOverAMarkedRangeLeavesNoneToTakeUp) {
  ExpectNothingTakesUpTheRange({"marked wrap", true, VK_OEM_4, L"今日は「あした」の天気"});
}

// A range too long to wrap becomes the bracket alone, in its own place too.
TEST(ProofreadReconversionTest, PlacedRangeTooLongToWrapBecomesTheBracket) {
  ProofreadReconversion test(L"前" + std::wstring(65537, L'a') + L"後");
  WrapsSelection bracket(test);
  test.context.page_caret = 0;
  ASSERT_EQ(test.Select({1, 65537, false, {}}), SelectResult::Ok);
  EXPECT_TRUE(bracket.Press());
  EXPECT_EQ(*test.text, L"前「後");
  EXPECT_EQ(test.context.composition, nullptr);
}

TEST(ProofreadReconversionTest, WithoutHostCandidatesOnlySuggestionsOpen) {
  {
    ProofreadReconversion test;
    EXPECT_EQ(SelectWithSuggestions(test, {"翌日", "あす"}), SelectResult::Ok);
    test.service.run_pending_proofread_reconversion_for_test();
    ASSERT_EQ(test.service.pending_reconversion_surface_for_test(), "明日");
    // The Host found no reading for the range.
    test.service.deliver_reconversion_result_for_test({});
    ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
    EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
              (std::vector<std::wstring>{L"翌日", L"あす"}));
  }
  {
    // Without suggestions an empty answer still opens nothing.
    ProofreadReconversion test;
    EXPECT_EQ(test.Select(), SelectResult::Ok);
    test.service.run_pending_proofread_reconversion_for_test();
    test.service.deliver_reconversion_result_for_test({});
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  }
}

TEST(ProofreadReconversionTest, SecureContextShowsNoSuggestions) {
  {
    ProofreadReconversion test;
    test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
    EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
    EXPECT_FALSE(test.service.has_pending_proofread_reconversion_for_test());
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
  }
  {
    // The context turns secure before the candidates open.
    ProofreadReconversion test;
    test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした"});
    EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
    test.service.set_foreground_app_for_test({"KeePass.exe", "KeePass", true});
    test.service.run_pending_proofread_reconversion_for_test();
    EXPECT_FALSE(test.service.has_reconversion_ui_for_test());
    EXPECT_TRUE(test.service.reconversion_shown_candidates_for_test().empty());
  }
}

TEST(ProofreadReconversionTest, SuggestionsStayOutOfTheCacheAndLaterReconversion) {
  ProofreadReconversion test;
  test.service.set_reconversion_cache_for_test(&test.context, L"明日", {L"あした", L"明晩"});
  EXPECT_EQ(SelectWithSuggestions(test, {"翌日"}), SelectResult::Ok);
  test.service.run_pending_proofread_reconversion_for_test();
  ASSERT_EQ(test.service.reconversion_shown_candidates_for_test().size(), 3u);
  EXPECT_EQ(test.service.reconversion_cache_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"明晩"}));
  KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(test.service.OnKeyDown(&test.context, VK_ESCAPE, 0, &eaten), S_OK);
  ASSERT_FALSE(test.service.has_reconversion_ui_for_test());

  IUnknown* unknown = nullptr;
  ASSERT_EQ(test.service.GetFunction(GUID_NULL, IID_ITfFnReconversion, &unknown), S_OK);
  ITfFnReconversion* function = nullptr;
  ASSERT_EQ(unknown->QueryInterface(IID_ITfFnReconversion, reinterpret_cast<void**>(&function)),
            S_OK);
  unknown->Release();
  ASSERT_NE(test.context.placed, nullptr);
  // Without focus, the application's own reconversion UI gets the Host's list only.
  test.service.set_text_edit_context_for_test(nullptr);
  ITfCandidateList* list = nullptr;
  ASSERT_EQ(function->GetReconversion(test.context.placed, &list), S_OK);
  ASSERT_NE(list, nullptr);
  ULONG count = 0;
  ASSERT_EQ(list->GetCandidateNum(&count), S_OK);
  EXPECT_EQ(count, 2u);
  list->Release();
  // With focus, the azooKey reconversion it opens offers the Host's only.
  test.service.set_text_edit_context_for_test(&test.context);
  list = nullptr;
  ASSERT_EQ(function->GetReconversion(test.context.placed, &list), S_OK);
  ASSERT_NE(list, nullptr);
  list->Release();
  ASSERT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(test.service.reconversion_shown_candidates_for_test(),
            (std::vector<std::wstring>{L"あした", L"明晩"}));
  function->Release();
}

}  // namespace

// DEV-2749: a replacement of the range the TIP itself selected, in Chromium.
struct TipSelectedReplacement {
  TipSelectedReplacement() {
    context.Attach(new TestContext(true));
    context->selectable = true;
    context->composable = true;
    context->page_caret = text->size();
    range = Range(3, 5);
    selection = Range(3, 5);
  }
  Microsoft::WRL::ComPtr<TestRange> Range(size_t start, size_t end) {
    Microsoft::WRL::ComPtr<TestRange> out;
    out.Attach(new TestRange(context.Get(), text, start, end, true));
    return out;
  }
  HRESULT Request(ITfRange* tip_selection) {
    return azookey::tsf::RequestCandidateReplacement(
        range.Get(), 1, L"明日", L"明晩", [this] { return wanted; },
        [this](HRESULT hr, TfEditCookie) { outcomes.push_back(hr); }, tip_selection);
  }
  Microsoft::WRL::ComPtr<TestContext> context;
  std::shared_ptr<std::wstring> text = std::make_shared<std::wstring>(L"今日は明日の天気");
  Microsoft::WRL::ComPtr<TestRange> range;
  Microsoft::WRL::ComPtr<TestRange> selection;
  bool wanted{true};
  std::vector<HRESULT> outcomes;
};

TEST(CandidateReplacementTest, TipSelectionIsReplacedInItsOwnLockAndTheCaretFollows) {
  for (const bool second_queued : {false, true}) {
    SCOPED_TRACE(second_queued);
    TipSelectedReplacement test;
    test.context->after_lock = [&] { test.context->refuse_sync = second_queued; };
    EXPECT_EQ(test.Request(test.selection.Get()), second_queued ? TF_S_ASYNC : S_OK);
    if (second_queued) {
      EXPECT_TRUE(test.outcomes.empty());
      EXPECT_EQ(*test.text, L"今日は明日の天気");
      test.context->RunDeferred();
    }
    EXPECT_EQ(test.outcomes, std::vector<HRESULT>{S_OK});
    EXPECT_EQ(*test.text, L"今日は明晩の天気");
    EXPECT_EQ(test.context->compositions_started, 1);
    EXPECT_EQ(test.context->composition, nullptr);
    ASSERT_NE(test.context->placed, nullptr);
    EXPECT_EQ(static_cast<TestRange*>(test.context->placed)->start(), 5u);
    EXPECT_EQ(static_cast<TestRange*>(test.context->placed)->end(), 5u);
  }
}

TEST(CandidateReplacementTest, OtherSelectionsAreReplacedWithoutAComposition) {
  TipSelectedReplacement test;
  test.context->page_caret.reset();
  EXPECT_EQ(test.Request(test.Range(3, 6).Get()), S_OK);
  EXPECT_EQ(test.outcomes, std::vector<HRESULT>{S_OK});
  EXPECT_EQ(*test.text, L"今日は明晩の天気");
  EXPECT_EQ(test.context->compositions_started, 0);
}

// Word queues a click's session (DEV-1926) and replaces a range in place.
TEST(CandidateReplacementTest, QueuedReplacementTakesOneSessionWithoutAComposition) {
  TipSelectedReplacement test;
  test.context->page_caret.reset();
  test.context->refuse_sync = true;
  EXPECT_EQ(test.Request(test.selection.Get()), TF_S_ASYNC);
  ASSERT_EQ(test.context->deferred.size(), 1u);
  test.context->RunDeferred();
  EXPECT_EQ(test.outcomes, std::vector<HRESULT>{S_OK});
  EXPECT_EQ(*test.text, L"今日は明晩の天気");
  EXPECT_EQ(test.context->compositions_started, 0);
  EXPECT_TRUE(test.context->deferred.empty());
}

// The prompt window passes its own limit; a candidate's stays as it was.
TEST(CandidateReplacementTest, LongerOriginalNeedsTheCallersLimit) {
  for (const size_t max_units : {azookey::tsf::kMaxReconversionUnits, size_t{4096}}) {
    SCOPED_TRACE(max_units);
    TipSelectedReplacement test;
    const std::wstring original(azookey::tsf::kMaxReconversionUnits + 1, L'明');
    *test.text = original;
    const auto range = test.Range(0, original.size());
    HRESULT outcome = E_PENDING;
    EXPECT_EQ(azookey::tsf::RequestCandidateReplacement(
                  range.Get(), 1, original, L"晩", [] { return true; },
                  [&](HRESULT hr, TfEditCookie) { outcome = hr; }, range.Get(), max_units),
              S_OK);
    const bool replaced = max_units > original.size();
    EXPECT_EQ(outcome, replaced ? S_OK : TF_E_NOCONVERSION);
    EXPECT_EQ(*test.text, replaced ? L"晩" : original);
  }
}

TEST(CandidateReplacementTest, UnfinishedReplacementKeepsTheTextAndLeavesNoComposition) {
  enum class Case { Refused, Terminated, Unwanted, Changed, NoSecondLock };
  for (const auto reason :
       {Case::Refused, Case::Terminated, Case::Unwanted, Case::Changed, Case::NoSecondLock}) {
    SCOPED_TRACE(static_cast<int>(reason));
    TipSelectedReplacement test;
    std::wstring expected = *test.text;
    if (reason == Case::Refused) {
      test.context->refuse_composition = true;
    } else {
      test.context->after_lock = [&] {
        ASSERT_NE(test.context->composition, nullptr);
        if (reason == Case::Terminated) {
          (void)test.context->composition_sink->OnCompositionTerminated(1,
                                                                        test.context->composition);
          test.context->composition = nullptr;
        } else if (reason == Case::Unwanted) {
          test.wanted = false;
        } else if (reason == Case::Changed) {
          expected[3] = (*test.text)[3] = L'昨';
        } else {
          test.context->refused_requests = 1;
        }
      };
    }
    const HRESULT hr = test.Request(test.selection.Get());
    EXPECT_EQ(*test.text, expected);
    EXPECT_EQ(test.context->composition, nullptr);
    if (reason == Case::NoSecondLock) {
      EXPECT_EQ(hr, TF_E_LOCKED);
      EXPECT_TRUE(test.outcomes.empty());
      EXPECT_TRUE(test.context->flags_seen.back() & TF_ES_ASYNC);
    } else {
      EXPECT_EQ(hr, S_OK);
      ASSERT_EQ(test.outcomes.size(), 1u);
      EXPECT_TRUE(FAILED(test.outcomes[0]));
    }
    // Chromium would drop the text after the selection from an ended composition.
    if (reason != Case::Refused && reason != Case::Terminated) {
      ASSERT_NE(test.context->placed, nullptr);
      EXPECT_EQ(static_cast<TestRange*>(test.context->placed)->start(), 5u);
    }
  }
}

// A mark is written to only when it stands over the range asked for.
TEST(CandidateReplacementTest, MarkOverAnotherRangeIsOnlyEnded) {
  for (const size_t start : {size_t{3}, size_t{5}}) {
    SCOPED_TRACE(start);
    TipSelectedReplacement test;
    *test.text = L"今日は明日明日";
    test.context->page_caret.reset();
    const auto marked = test.Range(start, start + 2);
    auto mark = std::make_shared<azookey::tsf::TipRangeComposition>(
        azookey::tsf::TipRangeComposition::Leave::CaretAtEnd);
    ASSERT_EQ(mark->Start(test.context.Get(), marked.Get(), 1), S_OK);
    HRESULT outcome = E_PENDING;
    EXPECT_EQ(azookey::tsf::RequestCandidateReplacement(
                  test.range.Get(), 1, L"明日", L"明晩", [] { return true; },
                  [&](HRESULT hr, TfEditCookie) { outcome = hr; }, test.selection.Get(),
                  azookey::tsf::kMaxReconversionUnits, mark),
              S_OK);
    EXPECT_EQ(outcome, start == 3 ? S_OK : TF_E_NOCONVERSION);
    EXPECT_EQ(*test.text, start == 3 ? L"今日は明晩明日" : L"今日は明日明日");
    EXPECT_EQ(test.context->composition, nullptr);
  }
}

// An unwritten range does not take back a selection moved since (DEV-2753).
TEST(CandidateReplacementTest, QueuedEndLeavesASelectionTheUserMoved) {
  TipSelectedReplacement test;
  test.context->page_caret.reset();
  test.context->selection = test.selection.Get();
  test.context->after_lock = [&] {
    test.context->refused_requests = 1;
    test.context->refuse_sync = true;
  };
  EXPECT_EQ(test.Request(test.selection.Get()), TF_E_LOCKED);
  ASSERT_EQ(test.context->deferred.size(), 1u);
  const auto clicked = test.Range(0, 0);
  test.context->selection = clicked.Get();
  test.context->RunDeferred();
  EXPECT_EQ(test.context->composition, nullptr);
  EXPECT_EQ(test.context->selection, clicked.Get());
  EXPECT_EQ(*test.text, L"今日は明日の天気");
}

// DEV-1845 (legacy-parity-spec §1.4): over the reconversion's candidate list,
// undo and redo are eaten and do nothing; the list and the text stay.
TEST(ReconversionFunctionTest, UndoAndRedoChordsAreEatenOverTheCandidateList) {
  WordReconversionChoice test;
  ASSERT_NO_FATAL_FAILURE(test.Open());
  KeyboardStateGuard keyboard_state;
  keyboard_state.SetDown(VK_CONTROL, true);
  for (const WPARAM key : {WPARAM{'Z'}, WPARAM{'Y'}}) {
    SCOPED_TRACE(static_cast<int>(key));
    keyboard_state.Reapply();
    BOOL eaten = FALSE;
    ASSERT_EQ(test.service.OnTestKeyDown(&test.context, key, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);
    eaten = FALSE;
    ASSERT_EQ(test.service.OnKeyDown(&test.context, key, 0, &eaten), S_OK);
    EXPECT_TRUE(eaten);
  }
  keyboard_state.SetDown(VK_CONTROL, false);
  EXPECT_TRUE(test.service.has_reconversion_ui_for_test());
  EXPECT_EQ(*test.text, L"明日別");
}
