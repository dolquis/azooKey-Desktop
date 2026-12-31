#include <Windows.h>
#include <gtest/gtest.h>
#include <inputscope.h>
#include <msctf.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "KeyboardStateGuard.h"
#include "ProofreadPipeClient.h"
#include "azookey/core/AppProfileResolver.h"
#include "azookey/ipc/Json.h"
#include "azookey/tsf/AiInputGuard.h"
#include "azookey/tsf/ProofreadDocumentReader.h"
#include "azookey/tsf/ProofreadLauncher.h"
#include "azookey/tsf/SettingsLauncher.h"
#include "azookey/tsf/TextService.h"
#include "azookey/tsf/TipRuntimeLog.h"

// Batch correction view (docs/proofread-view-spec.md §2): the window cut to
// the DetectAnomalies limit, the document read, and the hotkey's privacy gate.

namespace {

using azookey::tsf::ProofreadCapture;
using azookey::tsf::ReadProofreadDocument;
using azookey::tsf::SelectProofreadWindow;

struct Document {
  std::wstring text;
  // Most code units one GetText call returns.
  size_t max_chunk{static_cast<size_t>(-1)};
  HRESULT get_text_result{S_OK};
  int get_text_calls{0};
  size_t code_units_read{0};
};

class TestContext;

// An input field that says IS_DEFAULT: an ordinary field the AI routes accept.
class DefaultInputScope final : public ITfInputScope {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfInputScope) return E_NOINTERFACE;
    *out = static_cast<ITfInputScope*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP GetInputScopes(InputScope** out, UINT* count) override {
    if (!out || !count) return E_POINTER;
    auto* buffer = static_cast<InputScope*>(CoTaskMemAlloc(sizeof(InputScope)));
    if (!buffer) return E_OUTOFMEMORY;
    *buffer = IS_DEFAULT;
    *out = buffer;
    *count = 1;
    return S_OK;
  }
  STDMETHODIMP GetPhrase(BSTR**, UINT* count) override {
    if (count) *count = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetRegularExpression(BSTR*) override { return E_NOTIMPL; }
  STDMETHODIMP GetSRGS(BSTR*) override { return E_NOTIMPL; }
  STDMETHODIMP GetXML(BSTR*) override { return E_NOTIMPL; }
};

class DefaultInputScopeProperty final : public ITfReadOnlyProperty {
 public:
  explicit DefaultInputScopeProperty(HRESULT read_result) : read_result_(read_result) {}

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfReadOnlyProperty) return E_NOINTERFACE;
    *out = static_cast<ITfReadOnlyProperty*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const auto remaining = --refs_;
    if (remaining == 0) delete this;
    return remaining;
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
    if (FAILED(read_result_)) return read_result_;
    value->vt = VT_UNKNOWN;
    value->punkVal = static_cast<IUnknown*>(&scope_);
    scope_.AddRef();
    return S_OK;
  }
  STDMETHODIMP GetContext(ITfContext** context) override {
    if (context) *context = nullptr;
    return E_NOTIMPL;
  }

 private:
  HRESULT read_result_;
  ULONG refs_{1};
  DefaultInputScope scope_;
};

class TestRange final : public ITfRange {
 public:
  TestRange(TestContext* context, std::shared_ptr<Document> document, size_t start, size_t end)
      : context_(context), document_(std::move(document)), start_(start), end_(end) {}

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
    if (!refs) delete this;
    return refs;
  }
  STDMETHODIMP GetText(TfEditCookie, DWORD flags, WCHAR* out, ULONG max, ULONG* length) override {
    if (!out || !length) return E_POINTER;
    ++document_->get_text_calls;
    *length = 0;
    if (FAILED(document_->get_text_result)) return document_->get_text_result;
    const size_t size = (std::min)({static_cast<size_t>(max), end_ - start_, document_->max_chunk});
    std::copy_n(document_->text.data() + start_, size, out);
    *length = static_cast<ULONG>(size);
    document_->code_units_read += size;
    if (flags & TF_TF_MOVESTART) start_ += size;
    return S_OK;
  }
  STDMETHODIMP SetText(TfEditCookie, DWORD, const WCHAR*, LONG) override { return E_NOTIMPL; }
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
                                   static_cast<LONG>(document_->text.size() - end_));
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
    if (anchor == TF_ANCHOR_START)
      end_ = start_;
    else
      start_ = end_;
    return S_OK;
  }
  STDMETHODIMP IsEqualStart(TfEditCookie, ITfRange*, TfAnchor, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP IsEqualEnd(TfEditCookie, ITfRange*, TfAnchor, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP CompareStart(TfEditCookie, ITfRange*, TfAnchor, LONG*) override { return E_NOTIMPL; }
  STDMETHODIMP CompareEnd(TfEditCookie, ITfRange*, TfAnchor, LONG*) override { return E_NOTIMPL; }
  STDMETHODIMP AdjustForInsert(TfEditCookie, ULONG, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP GetGravity(TfGravity*, TfGravity*) override { return E_NOTIMPL; }
  STDMETHODIMP SetGravity(TfEditCookie, TfGravity, TfGravity) override { return E_NOTIMPL; }
  STDMETHODIMP Clone(ITfRange** out) override {
    if (!out) return E_POINTER;
    *out = new TestRange(context_, document_, start_, end_);
    return S_OK;
  }
  STDMETHODIMP GetContext(ITfContext** out) override;

  size_t start() const { return start_; }
  size_t end() const { return end_; }

 private:
  ~TestRange() = default;

  TestContext* context_;
  std::shared_ptr<Document> document_;
  size_t start_;
  size_t end_;
  ULONG refs_{1};
};

// Another document of the thread; only its identity is used.
class TestDocumentMgr final : public ITfDocumentMgr {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfDocumentMgr) return E_NOINTERFACE;
    *out = static_cast<ITfDocumentMgr*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = --refs_;
    if (!refs) delete this;
    return refs;
  }
  STDMETHODIMP CreateContext(TfClientId, DWORD, IUnknown*, ITfContext**, TfEditCookie*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP Push(ITfContext*) override { return E_NOTIMPL; }
  STDMETHODIMP Pop(DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP GetTop(ITfContext**) override { return E_NOTIMPL; }
  STDMETHODIMP GetBase(ITfContext**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumContexts(IEnumTfContexts**) override { return E_NOTIMPL; }

 private:
  ~TestDocumentMgr() = default;
  ULONG refs_{1};
};

// What ActivateEx needs, and no more.
class TestThreadMgr final : public ITfThreadMgr, public ITfKeystrokeMgr, public ITfSource {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_ITfThreadMgr)
      *out = static_cast<ITfThreadMgr*>(this);
    else if (iid == IID_ITfKeystrokeMgr)
      *out = static_cast<ITfKeystrokeMgr*>(this);
    else if (iid == IID_ITfSource)
      *out = static_cast<ITfSource*>(this);
    return *out ? S_OK : E_NOINTERFACE;
  }
  // Outlives the service that holds it.
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP Activate(TfClientId*) override { return E_NOTIMPL; }
  STDMETHODIMP Deactivate() override { return E_NOTIMPL; }
  STDMETHODIMP CreateDocumentMgr(ITfDocumentMgr**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumDocumentMgrs(IEnumTfDocumentMgrs**) override { return E_NOTIMPL; }
  STDMETHODIMP GetFocus(ITfDocumentMgr**) override { return E_NOTIMPL; }
  STDMETHODIMP SetFocus(ITfDocumentMgr*) override { return E_NOTIMPL; }
  STDMETHODIMP AssociateFocus(HWND, ITfDocumentMgr*, ITfDocumentMgr**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP IsThreadFocus(BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP GetFunctionProvider(REFCLSID, ITfFunctionProvider**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumFunctionProviders(IEnumTfFunctionProviders**) override { return E_NOTIMPL; }
  STDMETHODIMP GetGlobalCompartment(ITfCompartmentMgr**) override { return E_NOTIMPL; }
  STDMETHODIMP AdviseKeyEventSink(TfClientId, ITfKeyEventSink*, BOOL) override { return S_OK; }
  STDMETHODIMP UnadviseKeyEventSink(TfClientId) override { return S_OK; }
  STDMETHODIMP GetForeground(CLSID*) override { return E_NOTIMPL; }
  STDMETHODIMP TestKeyDown(WPARAM, LPARAM, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP TestKeyUp(WPARAM, LPARAM, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP KeyDown(WPARAM, LPARAM, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP KeyUp(WPARAM, LPARAM, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP GetPreservedKey(ITfContext*, const TF_PRESERVEDKEY*, GUID*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP IsPreservedKey(REFGUID, const TF_PRESERVEDKEY*, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP PreserveKey(TfClientId, REFGUID, const TF_PRESERVEDKEY*, const WCHAR*,
                           ULONG) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP UnpreserveKey(REFGUID, const TF_PRESERVEDKEY*) override { return E_NOTIMPL; }
  STDMETHODIMP SetPreservedKeyDescription(REFGUID, const WCHAR*, ULONG) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP GetPreservedKeyDescription(REFGUID, BSTR*) override { return E_NOTIMPL; }
  STDMETHODIMP SimulatePreservedKey(ITfContext*, REFGUID, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP AdviseSink(REFIID, IUnknown*, DWORD* cookie) override {
    if (!cookie) return E_POINTER;
    *cookie = 1;
    return S_OK;
  }
  STDMETHODIMP UnadviseSink(DWORD) override { return S_OK; }
};

class TestContext final : public ITfContext {
 public:
  explicit TestContext(std::shared_ptr<Document> document) : document_(std::move(document)) {}

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfContext) return E_NOINTERFACE;
    *out = static_cast<ITfContext*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override { return --refs_; }
  STDMETHODIMP RequestEditSession(TfClientId, ITfEditSession* edit, DWORD flags,
                                  HRESULT* result) override {
    if (!result) return E_POINTER;
    flags_seen.push_back(flags);
    if (auto during = std::exchange(during_session, {})) during();
    *result = permit ? edit->DoEditSession(1) : TF_E_LOCKED;
    return S_OK;
  }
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
    out[0].range = new TestRange(this, document_, *selection, *selection);
    *fetched = 1;
    return S_OK;
  }
  STDMETHODIMP SetSelection(TfEditCookie, ULONG count, const TF_SELECTION* in) override {
    if (!count || !in || !in->range) return E_INVALIDARG;
    const auto* range = dynamic_cast<TestRange*>(in->range);
    if (!range) return E_INVALIDARG;
    selected = std::make_pair(range->start(), range->end());
    return S_OK;
  }
  STDMETHODIMP GetStart(TfEditCookie, ITfRange** out) override {
    if (!out) return E_POINTER;
    *out = new TestRange(this, document_, 0, 0);
    return S_OK;
  }
  STDMETHODIMP GetEnd(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
  STDMETHODIMP GetActiveView(ITfContextView**) override { return E_NOTIMPL; }
  STDMETHODIMP EnumViews(IEnumTfContextViews**) override { return E_NOTIMPL; }
  STDMETHODIMP GetStatus(TF_STATUS*) override { return E_NOTIMPL; }
  STDMETHODIMP GetProperty(REFGUID, ITfProperty**) override { return E_NOTIMPL; }
  STDMETHODIMP GetAppProperty(REFGUID guid, ITfReadOnlyProperty** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!provides_input_scope || guid != GUID_PROP_INPUTSCOPE) return E_NOTIMPL;
    *out = new (std::nothrow) DefaultInputScopeProperty(input_scope_value_result);
    return *out ? S_OK : E_OUTOFMEMORY;
  }
  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumProperties(IEnumTfProperties**) override { return E_NOTIMPL; }
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr**) override { return E_NOTIMPL; }
  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**) override {
    return E_NOTIMPL;
  }

  bool permit{true};
  // The selection start; nullopt makes GetSelection fail.
  std::optional<size_t> selection;
  // The range SetSelection last received.
  std::optional<std::pair<size_t, size_t>> selected;
  // A provided property answers IS_DEFAULT unless its value read fails.
  bool provides_input_scope{true};
  HRESULT input_scope_value_result{S_OK};
  std::vector<DWORD> flags_seen;
  // Runs once, inside the next edit session.
  std::function<void()> during_session;

 private:
  std::shared_ptr<Document> document_;
  ULONG refs_{1};
};

STDMETHODIMP TestRange::GetContext(ITfContext** out) {
  if (!out) return E_POINTER;
  *out = context_;
  context_->AddRef();
  return S_OK;
}

std::shared_ptr<Document> MakeDocument(std::wstring text) {
  auto document = std::make_shared<Document>();
  document->text = std::move(text);
  return document;
}

TEST(ProofreadWindowTest, KeepsTextThatFitsWhole) {
  const auto window = SelectProofreadWindow(L"今日は晴れ。", 2, 1024);
  EXPECT_EQ(window.start, 0u);
  EXPECT_EQ(window.length, 6u);
}

TEST(ProofreadWindowTest, GrowsAlternatelyAroundTheAnchor) {
  const auto window = SelectProofreadWindow(L"0123456789", 5, 4);
  EXPECT_EQ(window.start, 3u);
  EXPECT_EQ(window.length, 4u);
}

TEST(ProofreadWindowTest, CountsUtf8BytesOfJapaneseText) {
  // Each kana is 3 UTF-8 bytes; 7 bytes hold two.
  const auto window = SelectProofreadWindow(L"あいう", 1, 7);
  EXPECT_EQ(window.start, 0u);
  EXPECT_EQ(window.length, 2u);
}

TEST(ProofreadWindowTest, NeverSplitsASurrogatePair) {
  const std::wstring text = L"a\U0001F600b";  // a, D83D, DE00, b
  // An anchor inside the pair starts before it; the pair is 4 bytes.
  auto window = SelectProofreadWindow(text, 2, 4);
  EXPECT_EQ(window.start, 1u);
  EXPECT_EQ(window.length, 2u);
  // A pair that does not fit stops that side instead of taking half.
  window = SelectProofreadWindow(text, 1, 3);
  EXPECT_EQ(window.start, 0u);
  EXPECT_EQ(window.length, 1u);
  window = SelectProofreadWindow(text, 3, 3);
  EXPECT_EQ(window.start, 3u);
  EXPECT_EQ(window.length, 1u);
}

TEST(ProofreadWindowTest, CountsAnUnpairedSurrogateAsReplacementCharacter) {
  const std::wstring text{L'a', static_cast<wchar_t>(0xd800), L'b'};
  const auto window = SelectProofreadWindow(text, 0, 4);
  EXPECT_EQ(window.start, 0u);
  EXPECT_EQ(window.length, 2u);
}

TEST(ProofreadWindowTest, ClampsAnAnchorPastTheEnd) {
  const auto window = SelectProofreadWindow(L"abc", 10, 2);
  EXPECT_EQ(window.start, 1u);
  EXPECT_EQ(window.length, 2u);
}

TEST(ProofreadDocumentReaderTest, ReadsTheWholeDocumentAroundTheSelection) {
  auto document = MakeDocument(L"一行目。\r\n二行目の文。");
  TestContext context(document);
  context.selection = 4;
  const auto result = ReadProofreadDocument(&context, 7);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->text, document->text);
  EXPECT_EQ(result->anchor, 4u);
  EXPECT_FALSE(result->truncated);
  ASSERT_EQ(context.flags_seen.size(), 1u);
  EXPECT_EQ(context.flags_seen[0], static_cast<DWORD>(TF_ES_SYNC | TF_ES_READ));
}

TEST(ProofreadDocumentReaderTest, ReadsInChunksTheApplicationHandsOut) {
  auto document = MakeDocument(L"段落の本文を少しずつ返すアプリ。");
  document->max_chunk = 3;
  TestContext context(document);
  context.selection = 7;
  const auto result = ReadProofreadDocument(&context, 7);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->text, document->text);
  EXPECT_EQ(result->anchor, 7u);
  EXPECT_GT(document->get_text_calls, 2);
}

TEST(ProofreadDocumentReaderTest, StartsAtTheDocumentStartWithoutASelection) {
  auto document = MakeDocument(L"選択の無い文書。");
  TestContext context(document);
  const auto result = ReadProofreadDocument(&context, 7);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->text, document->text);
  EXPECT_EQ(result->anchor, 0u);
}

TEST(ProofreadDocumentReaderTest, CutsALargeDocumentToTheLimitAroundTheSelection) {
  constexpr size_t kSize = 200000;
  auto document = MakeDocument(std::wstring(kSize, L'a'));
  TestContext context(document);
  context.selection = kSize / 2;
  const auto result = ReadProofreadDocument(&context, 7);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->text.size(), azookey::ipc::kMaxAnomalyTextBytes);
  EXPECT_EQ(result->anchor, azookey::ipc::kMaxAnomalyTextBytes / 2);
  EXPECT_TRUE(result->truncated);
  // Reads stop at the reach on each side instead of the whole document.
  EXPECT_LE(document->code_units_read, 2 * azookey::tsf::kProofreadReadCodeUnits);
}

TEST(ProofreadDocumentReaderTest, KeepsTheUtf8LimitForJapaneseText) {
  auto document = MakeDocument(std::wstring(50000, L'あ'));
  TestContext context(document);
  context.selection = 25000;
  const auto result = ReadProofreadDocument(&context, 7);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->text.size(), azookey::ipc::kMaxAnomalyTextBytes / 3);
  EXPECT_TRUE(result->truncated);
}

TEST(ProofreadDocumentReaderTest, ReportsNothingForAnEmptyDocument) {
  TestContext context(MakeDocument(L""));
  context.selection = 0;
  EXPECT_FALSE(ReadProofreadDocument(&context, 7));
}

TEST(ProofreadDocumentReaderTest, ReportsNothingWhenTheSessionIsRefused) {
  TestContext context(MakeDocument(L"本文"));
  context.selection = 0;
  context.permit = false;
  EXPECT_FALSE(ReadProofreadDocument(&context, 7));
}

TEST(ProofreadDocumentReaderTest, ReportsNothingWhenTheApplicationCannotGiveText) {
  auto document = MakeDocument(L"本文");
  document->get_text_result = E_NOTIMPL;
  TestContext context(document);
  context.selection = 1;
  EXPECT_FALSE(ReadProofreadDocument(&context, 7));
}

TEST(ProofreadDocumentReaderTest, ReportsNothingWithoutAContext) {
  EXPECT_FALSE(ReadProofreadDocument(nullptr, 7));
}

std::wstring g_launch_parameters;
int g_launches = 0;
ULONG g_launch_mask = 0;
HWND g_launch_owner = nullptr;
// Runs inside ShellExecuteExW; its result is what the launch returns.
std::function<BOOL()> g_during_launch;

BOOL WINAPI CaptureLaunch(SHELLEXECUTEINFOW* info) {
  g_launch_parameters = info->lpParameters ? info->lpParameters : L"";
  g_launch_mask = info->fMask;
  g_launch_owner = info->hwnd;
  ++g_launches;
  return g_during_launch ? g_during_launch() : TRUE;
}

BOOL FailLaunch() {
  SetLastError(ERROR_FILE_NOT_FOUND);
  return FALSE;
}

// Launch threads that the test runs when it wants to.
std::vector<std::function<void()>> g_deferred_launches;

HRESULT LaunchHere(std::function<void()> body) {
  body();
  return S_OK;
}

HRESULT DeferLaunch(std::function<void()> body) {
  g_deferred_launches.push_back(std::move(body));
  return S_OK;
}

HRESULT RefuseLaunchThread(std::function<void()>) { return E_OUTOFMEMORY; }

// A thread already in the multithreaded apartment refuses the launch's own
// CoInitializeEx.
HRESULT LaunchWithoutCom(std::function<void()> body) {
  std::thread([&] {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    body();
    if (SUCCEEDED(hr)) CoUninitialize();
  }).join();
  return S_OK;
}

void RunDeferredLaunches() {
  for (auto& body : std::exchange(g_deferred_launches, {})) body();
}

// Dispatches what is already posted to this thread.
void DrainMessages() {
  MSG msg;
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

bool AcceptAnyClient(HANDLE) noexcept { return true; }

namespace proofread = azookey::ipc::proofread;

// The hotkey (Ctrl+Shift+Space through the key sinks) reads nothing
// from a context whose text may not leave the TIP (DEV-1532 contract), and
// opens the settings app on a session pipe.
class ProofreadHotkeyTest : public ::testing::Test {
 protected:
  void SetUp() override {
    g_launch_parameters.clear();
    g_launches = 0;
    document_mgr_.Attach(new TestDocumentMgr);
    azookey::tsf::testing::SetProofreadLaunchExecutorForTest(&LaunchHere);
    azookey::tsf::testing::SetSettingsLauncherForTest(L"C:\\azooKey\\azookey_settings.exe",
                                                      &CaptureLaunch);
    azookey::tsf::testing::SetProofreadClientVerifierForTest(&AcceptAnyClient);
    service_.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
    service_.set_privacy_settings_for_test(
        R"({"privacy":{"mode":"normal","externalAiConsent":true}})");
  }
  void TearDown() override {
    azookey::tsf::testing::SetProofreadClientVerifierForTest(nullptr);
    azookey::tsf::testing::SetProofreadLaunchExecutorForTest(nullptr);
    azookey::tsf::testing::ClearSettingsLauncherForTest();
    g_during_launch = nullptr;
    g_deferred_launches.clear();
  }

  // The token the settings app was launched with.
  std::string LaunchedToken() const {
    constexpr std::wstring_view kPrefix = L"--proofread-session ";
    if (g_launch_parameters.rfind(kPrefix, 0) != 0) return {};
    std::string token;
    for (const wchar_t c : g_launch_parameters.substr(kPrefix.size()))
      token.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return token;
  }

  struct ClientRun {
    std::optional<proofread::DocumentMessage> document;
    std::optional<proofread::SelectResult> result;
  };

  // Plays the settings app: reads the document and, when given, sends one
  // select request, while this thread runs the TIP's message loop.
  ClientRun RunClient(std::optional<proofread::SelectRequest> request) {
    ClientRun run;
    std::atomic<bool> finished{false};
    const auto token = LaunchedToken();
    std::thread client_thread([&] {
      azookey::tsf::test::ProofreadPipeClient client;
      if (client.Connect(token)) {
        if (const auto json = client.Read(proofread::kMaxDocumentFrameBytes))
          run.document = proofread::ParseDocumentMessage(*json);
        if (request && client.Write(proofread::BuildSelectRequest(*request))) {
          if (const auto json = client.Read(proofread::kMaxRequestFrameBytes))
            run.result = proofread::ParseSelectResponse(*json);
        }
      }
      finished = true;
    });
    EXPECT_TRUE(azookey::tsf::test::PumpUntil([&] { return finished.load(); }));
    client_thread.join();
    return run;
  }

  // Probes the key and delivers it, even one the probe left to the
  // application: the two answers must agree. A repeat leaves the key down.
  BOOL Press(ITfContext* context, LPARAM key_data = 0,
             std::initializer_list<int> modifiers = {VK_CONTROL, VK_SHIFT}) {
    const BOOL eaten = Hold(context, key_data, modifiers);
    BOOL up = TRUE;
    EXPECT_EQ(service_.OnKeyUp(context, VK_SPACE, 0, &up), S_OK);
    EXPECT_FALSE(up);
    return eaten;
  }

  BOOL Hold(ITfContext* context, LPARAM key_data = 0,
            std::initializer_list<int> modifiers = {VK_CONTROL, VK_SHIFT}) {
    azookey::tsf::test::KeyboardStateGuard keyboard_state;
    for (const int modifier : modifiers) keyboard_state.SetDown(modifier, true);
    keyboard_state.Reapply();
    BOOL probed = FALSE;
    EXPECT_EQ(service_.OnTestKeyDown(context, VK_SPACE, key_data, &probed), S_OK);
    BOOL eaten = FALSE;
    EXPECT_EQ(service_.OnKeyDown(context, VK_SPACE, key_data, &eaten), S_OK);
    EXPECT_EQ(probed, eaten);
    return eaten;
  }

  // Ctrl+Shift with one key, to the probe or to the key alone.
  BOOL Send(ITfContext* context, bool probe, WPARAM key = VK_SPACE) {
    azookey::tsf::test::KeyboardStateGuard keyboard_state;
    for (const int modifier : {VK_CONTROL, VK_SHIFT}) keyboard_state.SetDown(modifier, true);
    keyboard_state.Reapply();
    BOOL eaten = FALSE;
    EXPECT_EQ(probe ? service_.OnTestKeyDown(context, key, 0, &eaten)
                    : service_.OnKeyDown(context, key, 0, &eaten),
              S_OK);
    return eaten;
  }

  void KeyUp(ITfContext* context) {
    BOOL eaten = TRUE;
    EXPECT_EQ(service_.OnKeyUp(context, VK_SPACE, 0, &eaten), S_OK);
  }

  // The next key asks for an edit session before anything else, as one does
  // after a field whose input scope could not be read. `during` runs in it.
  void ReadScopeBeforeTheNextKey(TestContext& context, std::function<void()> during) {
    service_.mark_input_scope_field_on_activation_for_test(document_mgr_.Get());
    context.during_session = std::move(during);
  }

  // A session keeps a reference to its context, so the contexts outlive the
  // service (members are destroyed in reverse order).
  TestContext& NewContext(std::shared_ptr<Document> document) {
    return contexts_.emplace_back(std::move(document));
  }

  azookey::tsf::ScopedFocusClassificationForTest focus_{azookey::tsf::InputScopeClass::Normal};
  std::deque<TestContext> contexts_;
  Microsoft::WRL::ComPtr<ITfDocumentMgr> document_mgr_;
  TestThreadMgr thread_mgr_;
  azookey::tsf::TextService service_;
};

TEST_F(ProofreadHotkeyTest, CapturesTheDocumentInAnOrdinaryContext) {
  auto document = MakeDocument(L"校正する本文。");
  auto& context = NewContext(document);
  context.selection = 3;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Captured);
  EXPECT_EQ(capture->document.text, document->text);
  EXPECT_EQ(capture->document.anchor, 3u);
}

TEST_F(ProofreadHotkeyTest, ReadsNoTextFromASecureContext) {
  service_.set_privacy_settings_for_test(R"({"privacy":{"mode":"secure"}})");
  auto document = MakeDocument(L"秘密の本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Blocked);
  EXPECT_TRUE(capture->document.text.empty());
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, ReadsNoTextWhereLearningIsNotAllowed) {
  service_.set_privacy_settings_for_test(R"({"privacy":{"mode":"private"}})");
  auto document = MakeDocument(L"学習しない文脈の本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Blocked);
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, CapturesTextWhenInputScopeIsNotProvided) {
  auto document = MakeDocument(L"入力 scope を提供しない欄の本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  context.provides_input_scope = false;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Captured);
  EXPECT_EQ(document->get_text_calls, 1);
}

// E_FAIL with an empty value is how a WinUI 3 text box names no scope (DEV-2735).
TEST_F(ProofreadHotkeyTest, CapturesTextWhenInputScopeValueIsEFailAndEmpty) {
  auto document = MakeDocument(L"入力 scope を指定しない欄の本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  context.input_scope_value_result = E_FAIL;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Captured);
  EXPECT_EQ(document->get_text_calls, 1);
}

TEST_F(ProofreadHotkeyTest, ReadsNoTextWhenInputScopeValueReadFails) {
  auto document = MakeDocument(L"入力 scope を読めない欄の本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  context.input_scope_value_result = E_UNEXPECTED;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Blocked);
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, ReadsNoTextInAnAppProfiledForLocalAi) {
  const auto json = azookey::ipc::json::Parse(
      R"({"profilesByApp":{"notepad.exe":{"aiBackend":"local-zenzai"}}})");
  ASSERT_TRUE(json);
  azookey::core::BracketSettings settings;
  settings.profiles = std::make_shared<const azookey::core::AppProfileResolver>(
      azookey::core::AppProfileResolver::FromSettings(*json));
  service_.set_bracket_settings_for_test(settings);
  auto document = MakeDocument(L"ローカルの AI だけを使うアプリの本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Blocked);
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, ReadsNoTextForAnUnresolvedApplication) {
  service_.set_foreground_app_for_test({"", "", false});
  service_.set_privacy_settings_for_test(
      R"({"privacy":{"mode":"normal","externalAiConsent":true,"autoSecureInput":false}})");
  auto document = MakeDocument(L"前面アプリを特定できないときの本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Blocked);
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, ReportsAnApplicationWithoutReadableText) {
  auto document = MakeDocument(L"");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto& capture = service_.proofread_capture_for_test();
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->status, ProofreadCapture::Status::Unavailable);
}

TEST_F(ProofreadHotkeyTest, LeavesTheKeyToTheApplicationDuringAReading) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  service_.preedit_kana_ = "か";
  EXPECT_FALSE(Press(&context));
  EXPECT_FALSE(service_.proofread_capture_for_test());
  service_.preedit_kana_.clear();
}

TEST_F(ProofreadHotkeyTest, LeavesTheKeyToTheApplicationInAlphanumericMode) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  azookey::tsf::test::KeyboardStateGuard keyboard_state;
  BOOL eaten = FALSE;
  ASSERT_EQ(service_.OnKeyDown(&context, VK_OEM_ATTN, 0, &eaten), S_OK);
  ASSERT_TRUE(eaten);
  EXPECT_FALSE(Press(&context));
  EXPECT_FALSE(service_.proofread_capture_for_test());
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, LaunchesTheSettingsAppWithOnlyTheSessionToken) {
  auto document = MakeDocument(L"校正する本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  EXPECT_TRUE(proofread::IsValidSessionToken(LaunchedToken()));
  EXPECT_EQ(g_launch_parameters.find(L"本文"), std::wstring::npos);
  // Launched from a thread without a message loop, and without a dialog or an
  // owner window of the application.
  EXPECT_NE(g_launch_mask & SEE_MASK_NOASYNC, 0u);
  EXPECT_NE(g_launch_mask & SEE_MASK_FLAG_NO_UI, 0u);
  EXPECT_EQ(g_launch_owner, nullptr);
  EXPECT_TRUE(service_.proofread_session_active_for_test());

  const auto run = RunClient(std::nullopt);
  ASSERT_TRUE(run.document);
  EXPECT_EQ(run.document->status, proofread::DocumentStatus::Captured);
  EXPECT_EQ(run.document->text, "校正する本文。");
  EXPECT_FALSE(run.document->secure);
  EXPECT_TRUE(run.document->learning_allowed);
}

TEST_F(ProofreadHotkeyTest, SecureContextOpensASessionWithoutText) {
  service_.set_privacy_settings_for_test(R"({"privacy":{"mode":"secure"}})");
  auto document = MakeDocument(L"秘密の本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto run = RunClient(proofread::SelectRequest{0, 1});
  ASSERT_TRUE(run.document);
  EXPECT_EQ(run.document->status, proofread::DocumentStatus::Blocked);
  EXPECT_TRUE(run.document->text.empty());
  EXPECT_TRUE(run.document->secure);
  EXPECT_EQ(run.result, proofread::SelectResult::ContextGone);
  EXPECT_FALSE(context.selected);
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, SelectsTheRequestedRangeOfTheCheckedText) {
  auto document = MakeDocument(L"前の行。\r\n校正する本文。");
  auto& context = NewContext(document);
  context.selection = 6;
  EXPECT_TRUE(Press(&context));
  const auto run = RunClient(proofread::SelectRequest{6, 2});
  EXPECT_EQ(run.result, proofread::SelectResult::Ok);
  ASSERT_TRUE(context.selected);
  EXPECT_EQ(context.selected->first, 6u);
  EXPECT_EQ(context.selected->second, 8u);
}

TEST_F(ProofreadHotkeyTest, RefusesToSelectAfterTheDocumentChanged) {
  auto document = MakeDocument(L"校正する本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  document->text[2] = L'X';
  const auto run = RunClient(proofread::SelectRequest{0, 2});
  EXPECT_EQ(run.result, proofread::SelectResult::DocumentChanged);
  EXPECT_FALSE(context.selected);
}

TEST_F(ProofreadHotkeyTest, RefusesARangeOutsideTheWindowOrInsideASurrogatePair) {
  auto document = MakeDocument(L"絵文字\U0001F600です。");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  for (const auto request : {proofread::SelectRequest{6, 5}, proofread::SelectRequest{4, 1}}) {
    const auto run = RunClient(request);
    EXPECT_EQ(run.result, proofread::SelectResult::InvalidRange);
    // Each client run ends that session; start the next one.
    EXPECT_TRUE(Press(&context));
  }
  EXPECT_FALSE(context.selected);
}

TEST_F(ProofreadHotkeyTest, PressingAgainReplacesTheSession) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto first = LaunchedToken();
  EXPECT_TRUE(Press(&context));
  const auto second = LaunchedToken();
  EXPECT_NE(first, second);
  azookey::tsf::test::ProofreadPipeClient stale;
  EXPECT_FALSE(stale.Connect(first));
  EXPECT_TRUE(service_.proofread_session_active_for_test());
}

// The repeats of a held key stay the TIP's, and the session of the first press
// goes on.
TEST_F(ProofreadHotkeyTest, HoldingTheKeyOpensOneSession) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  // Space already down when the modifiers join is no press of the chord.
  EXPECT_TRUE(Press(&context, LPARAM{1} << 30));
  EXPECT_EQ(g_launches, 0);
  int launches = 0;
  // WPF leaves the bit clear on a repeat.
  for (const LPARAM repeat : {LPARAM{1} << 30, LPARAM{0}}) {
    SCOPED_TRACE(repeat);
    EXPECT_TRUE(Hold(&context));
    const auto token = LaunchedToken();
    const int reads = document->get_text_calls;
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(Hold(&context, repeat));
    EXPECT_EQ(g_launches, ++launches);
    EXPECT_EQ(LaunchedToken(), token);
    EXPECT_EQ(document->get_text_calls, reads);
    EXPECT_TRUE(service_.proofread_session_active_for_test());
    // The next press after a release is a new one.
    BOOL eaten = TRUE;
    ASSERT_EQ(service_.OnTestKeyUp(&context, VK_SPACE, 0, &eaten), S_OK);
    EXPECT_FALSE(eaten);
    EXPECT_TRUE(Press(&context));
    EXPECT_EQ(g_launches, ++launches);
  }
}

// The settings app may take the focus, and the key up with it.
TEST_F(ProofreadHotkeyTest, PressAfterAMissedKeyUpIsANewOne) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  Microsoft::WRL::ComPtr<ITfDocumentMgr> other;
  other.Attach(new TestDocumentMgr);
  const std::function<void()> missed[] = {
      [&] { EXPECT_EQ(service_.OnKillThreadFocus(), S_OK); },
      [&] { EXPECT_EQ(service_.OnSetFocus(FALSE), S_OK); },
      [&] { EXPECT_EQ(service_.OnSetFocus(other.Get(), nullptr), S_OK); },
      [&] { EXPECT_EQ(service_.Deactivate(), S_OK); },
      // The modifiers of the next chord come first.
      [&] {
        BOOL eaten = TRUE;
        EXPECT_EQ(service_.OnTestKeyDown(&context, VK_CONTROL, 0, &eaten), S_OK);
        EXPECT_FALSE(eaten);
      },
      [&] {
        BOOL eaten = TRUE;
        EXPECT_EQ(service_.OnKeyDown(&context, VK_CONTROL, 0, &eaten), S_OK);
        EXPECT_FALSE(eaten);
      }};
  int launches = 0;
  for (const auto& event : missed) {
    SCOPED_TRACE(launches);
    EXPECT_TRUE(Hold(&context));
    EXPECT_EQ(g_launches, ++launches);
    event();
    EXPECT_TRUE(Press(&context));
    EXPECT_EQ(g_launches, ++launches);
  }
}

// The same while the key reads the document for its session (DEV-2919).
TEST_F(ProofreadHotkeyTest, PressEndedDuringItsOwnReadIsNotHeld) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  Microsoft::WRL::ComPtr<ITfDocumentMgr> other;
  other.Attach(new TestDocumentMgr);
  const std::function<void()> ends[] = {
      [&] { EXPECT_EQ(service_.OnKillThreadFocus(), S_OK); },
      [&] { EXPECT_EQ(service_.OnSetFocus(FALSE), S_OK); },
      [&] { EXPECT_EQ(service_.OnSetFocus(other.Get(), nullptr), S_OK); },
      [&] {
        BOOL eaten = TRUE;
        EXPECT_EQ(service_.OnKeyUp(&context, VK_SPACE, 0, &eaten), S_OK);
      },
      // Another key, typed while the application runs its messages (DEV-2957).
      [&] {
        BOOL eaten = TRUE;
        EXPECT_EQ(service_.OnTestKeyDown(&context, VK_F9, 0, &eaten), S_OK);
        EXPECT_FALSE(eaten);
      },
      [&] {
        BOOL eaten = TRUE;
        EXPECT_EQ(service_.OnKeyDown(&context, VK_F9, 0, &eaten), S_OK);
        EXPECT_FALSE(eaten);
      }};
  int launches = 0;
  for (const auto& end : ends) {
    SCOPED_TRACE(launches);
    bool ran = false;
    context.during_session = [&] {
      ran = true;
      end();
    };
    EXPECT_TRUE(Hold(&context));
    EXPECT_TRUE(ran);
    EXPECT_EQ(g_launches, ++launches);
    EXPECT_TRUE(Press(&context));
    EXPECT_EQ(g_launches, ++launches);
  }
}

// A TIP deactivated while its key reads the document serves no session and
// starts no settings app (DEV-2957). The press ended with it.
TEST_F(ProofreadHotkeyTest, DeactivatedDuringTheReadOpensNothing) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  bool ran = false;
  context.during_session = [&] {
    ran = true;
    EXPECT_EQ(service_.Deactivate(), S_OK);
  };
  EXPECT_TRUE(Hold(&context));
  EXPECT_TRUE(ran);
  EXPECT_FALSE(service_.proofread_session_active_for_test());
  EXPECT_EQ(g_launches, 0);
  EXPECT_TRUE(Press(&context));
  EXPECT_TRUE(service_.proofread_session_active_for_test());
  EXPECT_EQ(g_launches, 1);
}

// Activated again before the read returns, it still serves nothing of the
// activation the key belonged to.
TEST_F(ProofreadHotkeyTest, ReactivatedDuringTheReadOpensNothing) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  ASSERT_EQ(service_.ActivateEx(&thread_mgr_, 1, 0), S_OK);
  bool ran = false;
  context.during_session = [&] {
    ran = true;
    EXPECT_EQ(service_.Deactivate(), S_OK);
    EXPECT_EQ(service_.ActivateEx(&thread_mgr_, 1, 0), S_OK);
  };
  EXPECT_TRUE(Hold(&context));
  EXPECT_TRUE(ran);
  EXPECT_FALSE(service_.proofread_session_active_for_test());
  EXPECT_EQ(g_launches, 0);
  EXPECT_TRUE(Press(&context));
  EXPECT_TRUE(service_.proofread_session_active_for_test());
  EXPECT_EQ(g_launches, 1);
  EXPECT_EQ(service_.Deactivate(), S_OK);
}

// A repeat whose edit session ends the press is still one of that press, in the
// probe as in the key, though WPF leaves its key data like a new one's.
TEST_F(ProofreadHotkeyTest, RepeatThatEndsThePressOpensNoOtherSession) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  int launches = 0;
  for (const bool released : {false, true}) {
    for (const bool in_probe : {true, false}) {
      SCOPED_TRACE(testing::Message() << "released " << released << " in probe " << in_probe);
      service_.set_key_message_time_for_test(1000);
      EXPECT_TRUE(Hold(&context));
      EXPECT_EQ(g_launches, ++launches);
      service_.set_key_message_time_for_test(1500);
      bool ran = false;
      ReadScopeBeforeTheNextKey(context, [&] {
        ran = true;
        if (released)
          KeyUp(&context);
        else
          EXPECT_EQ(service_.OnKillThreadFocus(), S_OK);
      });
      if (in_probe) EXPECT_TRUE(Send(&context, /*probe=*/true));
      EXPECT_EQ(ran, in_probe);
      EXPECT_TRUE(Send(&context, /*probe=*/false));
      EXPECT_TRUE(ran);
      EXPECT_EQ(g_launches, launches);
      if (in_probe && !released) {
        // The key came after the end, so it is still down.
        for (const uint32_t at : {2000u, 2033u}) {
          service_.set_key_message_time_for_test(at);
          EXPECT_TRUE(Hold(&context));
        }
        EXPECT_EQ(g_launches, launches);
        KeyUp(&context);
      }
      service_.set_key_message_time_for_test(3000);
      EXPECT_TRUE(Press(&context));
      EXPECT_EQ(g_launches, ++launches);
    }
  }
}

// A press handled inside an edit session of another key stays held once that
// key returns: the probe of an older press, or a key of its own.
TEST_F(ProofreadHotkeyTest, PressInsideAnotherKeyStaysHeldAfterIt) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  struct Outer {
    WPARAM key;
    bool probe;
    bool delivered;  // The key after its probe.
    bool released;   // Its key up came inside too.
  };
  int launches = 0;
  for (const Outer& outer :
       {Outer{VK_SPACE, true, false, true}, Outer{VK_SPACE, true, true, true},
        Outer{VK_SPACE, true, false, false}, Outer{VK_SPACE, true, true, false},
        Outer{VK_F9, true, false, false}, Outer{VK_F9, false, false, false}}) {
    SCOPED_TRACE(testing::Message()
                 << "key " << outer.key << " probe " << outer.probe << " delivered "
                 << outer.delivered << " released " << outer.released);
    service_.set_key_message_time_for_test(1000);
    bool ran = false;
    ReadScopeBeforeTheNextKey(context, [&] {
      ran = true;
      if (outer.released) KeyUp(&context);
      EXPECT_EQ(service_.OnKillThreadFocus(), S_OK);
      service_.set_key_message_time_for_test(1500);
      for (const int modifier : {VK_CONTROL, VK_SHIFT}) {
        BOOL eaten = TRUE;
        EXPECT_EQ(service_.OnTestKeyDown(&context, modifier, 0, &eaten), S_OK);
        EXPECT_FALSE(eaten);
      }
      EXPECT_TRUE(Hold(&context));
      EXPECT_EQ(g_launches, launches + 1);
    });
    EXPECT_EQ(Send(&context, outer.probe, outer.key), outer.key == VK_SPACE);
    ASSERT_TRUE(ran);
    ++launches;
    if (outer.delivered) EXPECT_TRUE(Send(&context, /*probe=*/false));
    for (const uint32_t at : {2000u, 2033u}) {
      service_.set_key_message_time_for_test(at);
      EXPECT_TRUE(Hold(&context));
    }
    EXPECT_EQ(g_launches, launches);
    KeyUp(&context);
    EXPECT_TRUE(Press(&context));
    EXPECT_EQ(g_launches, ++launches);
  }
}

// Turning the IME off gives the held key to the application. Turning it on
// again makes no press of the key that is still down.
TEST_F(ProofreadHotkeyTest, TurningTheImeOffWhileTheKeyIsHeldOpensNoOtherSession) {
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  EXPECT_TRUE(Hold(&context));
  service_.set_keyboard_open_for_test(false);
  EXPECT_FALSE(Hold(&context));
  service_.set_keyboard_open_for_test(true);
  EXPECT_TRUE(Hold(&context));
  EXPECT_EQ(g_launches, 1);
  service_.set_keyboard_open_for_test(false);
  EXPECT_FALSE(Press(&context));
  service_.set_keyboard_open_for_test(true);
  EXPECT_TRUE(Press(&context));
  EXPECT_EQ(g_launches, 2);
}

TEST_F(ProofreadHotkeyTest, OtherSpaceChordsOpenNothing) {
  service_.set_full_width_space_for_test(false);
  auto& context = NewContext(MakeDocument(L"本文"));
  context.selection = 0;
  EXPECT_FALSE(Press(&context, 0, {}));
  EXPECT_FALSE(Press(&context, 0, {VK_CONTROL}));
  EXPECT_FALSE(Press(&context, 0, {VK_CONTROL, VK_SHIFT, VK_MENU}));
  EXPECT_FALSE(Press(&context, 0, {VK_CONTROL, VK_SHIFT, VK_LWIN}));
  EXPECT_FALSE(service_.proofread_capture_for_test());
  EXPECT_EQ(g_launches, 0);
}

TEST_F(ProofreadHotkeyTest, PoppingTheContextEndsItsSession) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  auto& other = NewContext(MakeDocument(L"別の文書"));
  ASSERT_EQ(service_.OnPopContext(&other), S_OK);
  EXPECT_TRUE(service_.proofread_session_active_for_test());
  ASSERT_EQ(service_.OnPopContext(&context), S_OK);
  EXPECT_FALSE(service_.proofread_session_active_for_test());
}

TEST_F(ProofreadHotkeyTest, NoSessionWhenTheSettingsAppCannotStart) {
  g_during_launch = &FailLaunch;
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  EXPECT_TRUE(
      azookey::tsf::test::PumpUntil([&] { return !service_.proofread_session_active_for_test(); }));
  EXPECT_EQ(g_launches, 1);
}

// DEV-2750: the settings app may ask before the launch call returns, so the
// session must be in place before it is made.
TEST_F(ProofreadHotkeyTest, AnswersASelectThatArrivesDuringTheLaunch) {
  auto document = MakeDocument(L"校正する本文。");
  auto& context = NewContext(document);
  context.selection = 0;
  std::optional<proofread::DocumentMessage> served;
  std::optional<proofread::SelectResult> result;
  std::atomic<bool> finished{false};
  std::thread client_thread;
  bool answered = false;
  g_during_launch = [&]() -> BOOL {
    client_thread = std::thread([&, token = LaunchedToken()] {
      azookey::tsf::test::ProofreadPipeClient client;
      if (client.Connect(token)) {
        if (const auto json = client.Read(proofread::kMaxDocumentFrameBytes))
          served = proofread::ParseDocumentMessage(*json);
        if (client.Write(proofread::BuildSelectRequest({2, 2}))) {
          if (const auto json = client.Read(proofread::kMaxRequestFrameBytes))
            result = proofread::ParseSelectResponse(*json);
        }
      }
      finished = true;
    });
    answered = azookey::tsf::test::PumpUntil([&] { return finished.load(); });
    return TRUE;
  };
  EXPECT_TRUE(Press(&context));
  // Lets a client that got no answer go.
  service_.end_proofread_session_for_test();
  ASSERT_TRUE(client_thread.joinable());
  client_thread.join();
  EXPECT_TRUE(answered);
  ASSERT_TRUE(served);
  EXPECT_EQ(served->text, "校正する本文。");
  EXPECT_EQ(result, proofread::SelectResult::Ok);
}

// The key returns to the application while the launch is still running.
TEST_F(ProofreadHotkeyTest, KeyReturnsBeforeTheLaunchOnAnotherThreadEnds) {
  azookey::tsf::testing::SetProofreadLaunchExecutorForTest(nullptr);
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  const HANDLE key_returned = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ASSERT_NE(key_returned, nullptr);
  std::atomic<DWORD> launch_thread{0};
  std::atomic<DWORD> wait{WAIT_FAILED};
  std::atomic<APTTYPE> apartment{APTTYPE_CURRENT};
  g_during_launch = [&]() -> BOOL {
    launch_thread = GetCurrentThreadId();
    APTTYPE type = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
    if (SUCCEEDED(CoGetApartmentType(&type, &qualifier))) apartment = type;
    wait = WaitForSingleObject(key_returned, 10000);
    return TRUE;
  };
  EXPECT_TRUE(Press(&context));
  EXPECT_TRUE(service_.proofread_session_active_for_test());
  SetEvent(key_returned);
  EXPECT_TRUE(
      azookey::tsf::test::PumpUntil([&] { return service_.proofread_launcher_idle_for_test(); }));
  CloseHandle(key_returned);
  EXPECT_EQ(wait.load(), static_cast<DWORD>(WAIT_OBJECT_0));
  EXPECT_NE(launch_thread.load(), 0u);
  EXPECT_NE(launch_thread.load(), GetCurrentThreadId());
  // The first STA of a process is its main one.
  EXPECT_TRUE(apartment == APTTYPE_STA || apartment == APTTYPE_MAINSTA) << apartment.load();
  EXPECT_TRUE(service_.proofread_session_active_for_test());
}

// Presses during a running launch leave one more launch, for the last session.
TEST_F(ProofreadHotkeyTest, LaunchesOnlyTheNewestSessionThatWaited) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  std::vector<std::string> tokens;
  g_during_launch = [&]() -> BOOL {
    tokens.push_back(LaunchedToken());
    if (tokens.size() == 1) {
      EXPECT_TRUE(Press(&context));
      EXPECT_TRUE(Press(&context));
    }
    return TRUE;
  };
  EXPECT_TRUE(Press(&context));
  ASSERT_EQ(tokens.size(), 2u);
  azookey::tsf::test::ProofreadPipeClient stale;
  EXPECT_FALSE(stale.Connect(tokens[0]));
  EXPECT_TRUE(service_.proofread_session_active_for_test());
  const auto run = RunClient(proofread::SelectRequest{0, 1});
  ASSERT_TRUE(run.document);
  EXPECT_EQ(run.result, proofread::SelectResult::Ok);
}

TEST_F(ProofreadHotkeyTest, EndedSessionIsNeverLaunched) {
  azookey::tsf::testing::SetProofreadLaunchExecutorForTest(&DeferLaunch);
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  ASSERT_EQ(g_deferred_launches.size(), 1u);
  ASSERT_EQ(service_.OnPopContext(&context), S_OK);
  RunDeferredLaunches();
  EXPECT_EQ(g_launches, 0);
}

TEST_F(ProofreadHotkeyTest, FailureOfAnOlderLaunchKeepsTheNewSession) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  g_during_launch = &FailLaunch;
  EXPECT_TRUE(Press(&context));
  // The failure is posted but not delivered when the key is pressed again.
  g_during_launch = nullptr;
  EXPECT_TRUE(Press(&context));
  DrainMessages();
  EXPECT_EQ(g_launches, 2);
  EXPECT_TRUE(service_.proofread_session_active_for_test());
}

TEST_F(ProofreadHotkeyTest, FailureAfterDeactivateReachesNoSession) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  g_during_launch = [&]() -> BOOL {
    EXPECT_EQ(service_.Deactivate(), S_OK);
    return FailLaunch();
  };
  EXPECT_TRUE(Press(&context));
  EXPECT_FALSE(service_.proofread_session_active_for_test());
  // The other order: the failure is already posted when the TIP is deactivated.
  g_during_launch = &FailLaunch;
  EXPECT_TRUE(Press(&context));
  EXPECT_EQ(service_.Deactivate(), S_OK);
  g_during_launch = nullptr;
  EXPECT_TRUE(Press(&context));
  DrainMessages();
  EXPECT_TRUE(service_.proofread_session_active_for_test());
}

// A launch that cannot even begin ends its session like one that failed, and
// the next press works again.
TEST_F(ProofreadHotkeyTest, NoSessionWithoutALaunchThreadOrCom) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  for (const auto executor : {&RefuseLaunchThread, &LaunchWithoutCom}) {
    SCOPED_TRACE(executor == &RefuseLaunchThread ? "no thread" : "no COM");
    azookey::tsf::testing::SetProofreadLaunchExecutorForTest(executor);
    g_launches = 0;
    EXPECT_TRUE(Press(&context));
    EXPECT_TRUE(azookey::tsf::test::PumpUntil(
        [&] { return !service_.proofread_session_active_for_test(); }));
    EXPECT_EQ(g_launches, 0);
    EXPECT_TRUE(service_.proofread_launcher_idle_for_test());
    azookey::tsf::testing::SetProofreadLaunchExecutorForTest(&LaunchHere);
    EXPECT_TRUE(Press(&context));
    DrainMessages();
    EXPECT_EQ(g_launches, 1);
    EXPECT_TRUE(service_.proofread_session_active_for_test());
  }
}

// A select on a pipe whose session the TIP no longer holds is answered at once.
TEST_F(ProofreadHotkeyTest, AnswersContextGoneForASessionItNoLongerHolds) {
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_TRUE(Press(&context));
  const auto server = service_.detach_proofread_session_for_test();
  ASSERT_TRUE(server);
  const auto run = RunClient(proofread::SelectRequest{0, 1});
  EXPECT_EQ(run.result, proofread::SelectResult::ContextGone);
  EXPECT_FALSE(context.selected);
}

// The records that tell where a session was lost (docs/debugging.md) carry the
// session number and fixed words, never the token or the text.
TEST_F(ProofreadHotkeyTest, LogsTheLaunchAndTheEndWithoutTokenOrText) {
  const auto root = std::filesystem::temp_directory_path() /
                    (L"azookey-proofread-log-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                     std::to_wstring(GetTickCount64()));
  std::filesystem::create_directories(root);
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "tip";
  options.logs_directory = root;
  options.output_path = root / L"tip.jsonl";
  std::vector<std::string> tokens;
  {
    azookey::logging::RuntimeLogger logger(options);
    azookey::tsf::SetTipRuntimeLoggerForTest(&logger);
    auto document = MakeDocument(L"校正する本文。");
    auto& context = NewContext(document);
    context.selection = 0;
    EXPECT_TRUE(Press(&context));
    tokens.push_back(LaunchedToken());
    EXPECT_TRUE(Press(&context));
    tokens.push_back(LaunchedToken());
    EXPECT_EQ(service_.OnPopContext(&context), S_OK);
    g_during_launch = &FailLaunch;
    EXPECT_TRUE(Press(&context));
    tokens.push_back(LaunchedToken());
    EXPECT_TRUE(azookey::tsf::test::PumpUntil(
        [&] { return !service_.proofread_session_active_for_test(); }));
    g_during_launch = nullptr;
    EXPECT_TRUE(Press(&context));
    tokens.push_back(LaunchedToken());
    RunClient(std::nullopt);
    EXPECT_TRUE(azookey::tsf::test::PumpUntil(
        [&] { return !service_.proofread_session_active_for_test(); }));
    EXPECT_TRUE(Press(&context));
    tokens.push_back(LaunchedToken());
    EXPECT_EQ(service_.Deactivate(), S_OK);
    azookey::tsf::SetTipRuntimeLoggerForTest(nullptr);
  }
  std::string log;
  {
    std::ifstream in(options.output_path, std::ios::binary);
    log.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  std::error_code error;
  std::filesystem::remove_all(root, error);

  // Each record of one session, in order, as "event:word".
  std::vector<std::string> records;
  std::istringstream lines(log);
  for (std::string line; std::getline(lines, line);) {
    const auto json = azookey::ipc::json::Parse(line);
    ASSERT_TRUE(json) << line;
    const auto text = [&](const char* key) { return json->GetString(key).value_or(""); };
    const auto event = text("event");
    if (event == "proofread_launch") records.push_back("launch:" + text("stage"));
    if (event == "proofread_settings_launch_failed") records.push_back("launch_failed");
    if (event == "proofread_session_end") records.push_back("end:" + text("reason"));
  }
  const std::vector<std::string> expected{
      "launch:requested",  "launch:started",   "launch:finished", "end:replaced",
      "launch:requested",  "launch:started",   "launch:finished", "end:context_pop",
      "launch:requested",  "launch:started",   "launch:finished", "launch_failed",
      "end:launch_failed", "launch:requested", "launch:started",  "launch:finished",
      "end:server_end",    "launch:requested", "launch:started",  "launch:finished",
      "end:deactivate"};
  EXPECT_EQ(records, expected);
  for (const auto& token : tokens) {
    ASSERT_TRUE(proofread::IsValidSessionToken(token));
    EXPECT_EQ(log.find(token), std::string::npos);
  }
  EXPECT_EQ(log.find("本文"), std::string::npos);
}

TEST_F(ProofreadHotkeyTest, DisabledProcessLeavesTheKeyToTheApplication) {
  azookey::tsf::testing::SetProofreadEnabledForTest(false);
  auto document = MakeDocument(L"本文");
  auto& context = NewContext(document);
  context.selection = 0;
  EXPECT_FALSE(Press(&context));
  azookey::tsf::testing::SetProofreadEnabledForTest(std::nullopt);
  EXPECT_FALSE(service_.proofread_session_active_for_test());
  EXPECT_EQ(document->get_text_calls, 0);
}

TEST_F(ProofreadHotkeyTest, LeavesTheKeyToTheApplicationWithoutAContext) {
  EXPECT_FALSE(Press(nullptr));
  EXPECT_FALSE(service_.proofread_capture_for_test());
}

}  // namespace
