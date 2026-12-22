#pragma once

// The TSF document fakes and the key translations that the TIP tests share:
// an ITfContext over an in-memory document, on which the TIP starts, writes and
// ends a real composition. The including source file must include <initguid.h>
// before this header if no library it links defines the TSF GUIDs.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <inputscope.h>
#include <msctf.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "KeyboardStateGuard.h"
#include "azookey/tsf/TextService.h"

namespace azookey::tsf::test {

inline std::optional<WCHAR> TranslateDefaultOemCompositionCharacterForTest(WPARAM virtual_key,
                                                                           LPARAM) {
  std::array<BYTE, 256> keyboard_state{};
  if (!KeyboardStateGuard::ReadKeyboardState(keyboard_state.data())) return std::nullopt;
  const bool shift_down = (keyboard_state[VK_SHIFT] & 0x80) != 0;
  switch (virtual_key) {
    case VK_OEM_COMMA:
      return shift_down ? L'<' : L',';
    case VK_OEM_PERIOD:
      return shift_down ? L'>' : L'.';
    case VK_OEM_2:
      return shift_down ? L'?' : L'/';
    case '1':
      return shift_down ? L'!' : L'1';
    default:
      return std::nullopt;
  }
}

// The characters of the US and JIS layouts for the digit row and the OEM
// keys, unshifted and shifted (DEV-1811). 0 is a key without a character.
inline std::optional<WCHAR> TranslateLayoutForTest(WPARAM key, bool jis) {
  std::array<BYTE, 256> keyboard_state{};
  if (!KeyboardStateGuard::ReadKeyboardState(keyboard_state.data())) return std::nullopt;
  const bool shift = (keyboard_state[VK_SHIFT] & 0x80) != 0;
  static constexpr struct {
    WPARAM key;
    WCHAR us;
    WCHAR us_shift;
    WCHAR jis;
    WCHAR jis_shift;
  } kRows[] = {
      {'1', L'1', L'!', L'1', L'!'},          {'2', L'2', L'@', L'2', L'"'},
      {'3', L'3', L'#', L'3', L'#'},          {'4', L'4', L'$', L'4', L'$'},
      {'5', L'5', L'%', L'5', L'%'},          {'6', L'6', L'^', L'6', L'&'},
      {'7', L'7', L'&', L'7', L'\''},         {'8', L'8', L'*', L'8', L'('},
      {'9', L'9', L'(', L'9', L')'},          {'0', L'0', L')', L'0', 0},
      {VK_OEM_MINUS, L'-', L'_', L'-', L'='}, {VK_OEM_PLUS, L'=', L'+', L';', L'+'},
      {VK_OEM_1, L';', L':', L':', L'*'},     {VK_OEM_2, L'/', L'?', L'/', L'?'},
      {VK_OEM_3, L'`', L'~', L'@', L'`'},     {VK_OEM_4, L'[', L'{', L'[', L'{'},
      {VK_OEM_5, L'\\', L'|', L'\\', L'|'},   {VK_OEM_6, L']', L'}', L']', L'}'},
      {VK_OEM_7, L'\'', L'"', L'^', L'~'},    {VK_OEM_102, 0, 0, L'\\', L'_'},
      {VK_OEM_COMMA, L',', L'<', L',', L'<'}, {VK_OEM_PERIOD, L'.', L'>', L'.', L'>'},
  };
  for (const auto& row : kRows) {
    if (row.key != key) continue;
    const WCHAR c = jis ? (shift ? row.jis_shift : row.jis) : (shift ? row.us_shift : row.us);
    if (c == 0) return std::nullopt;
    return c;
  }
  return std::nullopt;
}

inline std::optional<WCHAR> TranslateUsLayoutForTest(WPARAM key, LPARAM) {
  return TranslateLayoutForTest(key, false);
}

class OemCompositionTranslationGuard {
 public:
  explicit OemCompositionTranslationGuard(
      azookey::tsf::testing::TranslateOemCompositionCharacterFnForTest translate =
          &TranslateDefaultOemCompositionCharacterForTest) {
    azookey::tsf::testing::SetTranslateOemCompositionCharacterForTest(translate);
  }

  ~OemCompositionTranslationGuard() {
    azookey::tsf::testing::ClearTranslateOemCompositionCharacterForTest();
  }
};

inline std::optional<char> TranslateDefaultAsciiDecimalDigitForTest(WPARAM virtual_key, LPARAM) {
  if (virtual_key >= VK_NUMPAD0 && virtual_key <= VK_NUMPAD9) {
    return static_cast<char>('0' + (virtual_key - VK_NUMPAD0));
  }
  if (virtual_key < '0' || virtual_key > '9') return std::nullopt;

  std::array<BYTE, 256> keyboard_state{};
  if (!KeyboardStateGuard::ReadKeyboardState(keyboard_state.data())) return std::nullopt;
  const bool shift_down = (keyboard_state[VK_SHIFT] & 0x80) != 0 ||
                          (keyboard_state[VK_LSHIFT] & 0x80) != 0 ||
                          (keyboard_state[VK_RSHIFT] & 0x80) != 0;
  return shift_down ? std::nullopt : std::optional<char>(static_cast<char>(virtual_key));
}

class AsciiDecimalDigitTranslationGuard {
 public:
  explicit AsciiDecimalDigitTranslationGuard(
      azookey::tsf::testing::TranslateAsciiDecimalDigitFnForTest translate =
          &TranslateDefaultAsciiDecimalDigitForTest) {
    azookey::tsf::testing::SetTranslateAsciiDecimalDigitForTest(translate);
  }

  ~AsciiDecimalDigitTranslationGuard() {
    azookey::tsf::testing::ClearTranslateAsciiDecimalDigitForTest();
  }
};

class FakeRange : public ITfRange {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
    if (!ppvObject) return E_POINTER;
    *ppvObject = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfRange) {
      *ppvObject = static_cast<ITfRange*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }

  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }

  STDMETHODIMP GetText(TfEditCookie, DWORD, WCHAR*, ULONG, ULONG* text_length) override {
    if (text_length) *text_length = 0;
    return E_NOTIMPL;
  }

  STDMETHODIMP SetText(TfEditCookie, DWORD, const WCHAR* text, LONG length) override {
    ++set_text_count;
    if (FAILED(set_text_result)) return set_text_result;
    last_text.assign(text, text + length);
    return set_text_result;
  }

  STDMETHODIMP GetFormattedText(TfEditCookie, IDataObject** data_object) override {
    if (data_object) *data_object = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP GetEmbedded(TfEditCookie, REFGUID, REFIID, IUnknown** object) override {
    if (object) *object = nullptr;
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
    if (!empty) return E_POINTER;
    *empty = last_text.empty() ? TRUE : FALSE;
    return S_OK;
  }

  STDMETHODIMP Collapse(TfEditCookie, TfAnchor anchor) override {
    ++collapse_count;
    last_anchor = anchor;
    return collapse_result;
  }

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
    *start = TF_GRAVITY_FORWARD;
    *end = TF_GRAVITY_FORWARD;
    return S_OK;
  }

  STDMETHODIMP SetGravity(TfEditCookie, TfGravity, TfGravity) override { return S_OK; }

  STDMETHODIMP Clone(ITfRange** clone) override {
    if (!clone) return E_POINTER;
    *clone = nullptr;
    if (FAILED(clone_result)) return clone_result;
    ITfRange* cloned_range = clone_range ? clone_range : static_cast<ITfRange*>(this);
    cloned_range->AddRef();
    *clone = cloned_range;
    return clone_result;
  }

  STDMETHODIMP GetContext(ITfContext** context) override {
    if (context) *context = nullptr;
    return E_NOTIMPL;
  }

  int set_text_count{0};
  int collapse_count{0};
  std::wstring last_text;
  TfAnchor last_anchor{TF_ANCHOR_START};
  HRESULT set_text_result{S_OK};
  HRESULT collapse_result{S_OK};
  HRESULT clone_result{S_OK};
  ITfRange* clone_range{nullptr};

 private:
  LONG ref_count_{1};
};

class NoopContext : public ITfContext {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
    if (!ppvObject) return E_POINTER;
    *ppvObject = nullptr;
    if (riid == IID_IUnknown && identity_unknown_) {
      identity_unknown_->AddRef();
      *ppvObject = identity_unknown_;
      return S_OK;
    }
    if (riid == IID_IUnknown || riid == IID_ITfContext) {
      *ppvObject = static_cast<ITfContext*>(this);
      AddRef();
      return S_OK;
    }
    if (riid == IID_ITfCompartmentMgr && compartment_mgr) {
      compartment_mgr->AddRef();
      *ppvObject = compartment_mgr;
      return S_OK;
    }
    if (riid == IID_ITfMouseTracker && mouse_tracker) {
      mouse_tracker->AddRef();
      *ppvObject = mouse_tracker;
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }

  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }

  STDMETHODIMP RequestEditSession(TfClientId tid, ITfEditSession* edit_session, DWORD flags,
                                  HRESULT* session_result) override {
    request_count++;
    if (throw_on_request) throw std::bad_alloc();
    requested_flags.push_back(flags);
    last_client_id = tid;
    last_flags = flags;
    if (!session_result) return E_POINTER;
    if (FAILED(request_result)) {
      *session_result = request_session_result;
      return request_result;
    }
    if (run_edit_session && edit_session) {
      *session_result = edit_session->DoEditSession(edit_cookie);
      return request_result;
    }
    *session_result = request_session_result;
    return request_result;
  }

  STDMETHODIMP InWriteSession(TfClientId, BOOL* write_session) override {
    if (!write_session) return E_POINTER;
    *write_session = FALSE;
    return S_OK;
  }

  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG selection_count, TF_SELECTION* selection,
                            ULONG* fetched) override {
    if (!fetched) return E_POINTER;
    *fetched = 0;
    if (!selection_range || selection_count == 0 || !selection) return E_NOTIMPL;
    selection[0] = {};
    selection_range->AddRef();
    selection[0].range = selection_range;
    *fetched = 1;
    return S_OK;
  }

  STDMETHODIMP SetSelection(TfEditCookie, ULONG selection_count,
                            const TF_SELECTION* selection) override {
    ++set_selection_count;
    last_selection_count = selection_count;
    last_selection_range = selection_count > 0 && selection ? selection[0].range : nullptr;
    return set_selection_result;
  }

  STDMETHODIMP GetStart(TfEditCookie, ITfRange** start) override {
    if (start) *start = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP GetEnd(TfEditCookie, ITfRange** end) override {
    if (end) *end = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP GetActiveView(ITfContextView** view) override {
    if (!view) return E_POINTER;
    *view = nullptr;
    if (FAILED(get_active_view_result)) return get_active_view_result;
    if (!active_view) return E_NOTIMPL;
    active_view->AddRef();
    *view = active_view;
    return S_OK;
  }

  STDMETHODIMP EnumViews(IEnumTfContextViews** enum_views) override {
    if (enum_views) *enum_views = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP GetStatus(TF_STATUS* status) override {
    if (!status) return E_POINTER;
    *status = {};
    status->dwDynamicFlags = status_dynamic_flags;
    return S_OK;
  }
  DWORD status_dynamic_flags{0};

  STDMETHODIMP GetProperty(REFGUID, ITfProperty** property) override {
    if (property) *property = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP GetAppProperty(REFGUID guid, ITfReadOnlyProperty** property) override {
    if (!property) return E_POINTER;
    *property = nullptr;
    if (guid != GUID_PROP_INPUTSCOPE || !input_scope_property) return E_NOTIMPL;
    input_scope_property->AddRef();
    *property = input_scope_property;
    return S_OK;
  }

  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty** property) override {
    if (property) *property = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP EnumProperties(IEnumTfProperties** enum_properties) override {
    if (enum_properties) *enum_properties = nullptr;
    return E_NOTIMPL;
  }

  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr** document_mgr) override {
    if (!document_mgr) return E_POINTER;
    *document_mgr = nullptr;
    if (!document_mgr_) return E_NOTIMPL;
    document_mgr_->AddRef();
    *document_mgr = document_mgr_;
    return S_OK;
  }

  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup** backup) override {
    if (backup) *backup = nullptr;
    return E_NOTIMPL;
  }

  int request_count{0};
  std::vector<DWORD> requested_flags;
  TfClientId last_client_id{TF_CLIENTID_NULL};
  DWORD last_flags{0};
  HRESULT request_result{S_OK};
  HRESULT request_session_result{S_OK};
  bool run_edit_session{false};
  TfEditCookie edit_cookie{1};
  ITfRange* selection_range{nullptr};
  ITfContextView* active_view{nullptr};
  HRESULT get_active_view_result{S_OK};
  ITfDocumentMgr* document_mgr_{nullptr};
  IUnknown* identity_unknown_{nullptr};
  ITfCompartmentMgr* compartment_mgr{nullptr};
  ITfMouseTracker* mouse_tracker{nullptr};
  bool throw_on_request{false};
  ITfReadOnlyProperty* input_scope_property{nullptr};
  int set_selection_count{0};
  ULONG last_selection_count{0};
  ITfRange* last_selection_range{nullptr};
  HRESULT set_selection_result{S_OK};

 private:
  LONG ref_count_{1};
};

class FakeComposition : public ITfComposition {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
    if (!ppvObject) return E_POINTER;
    *ppvObject = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfComposition) {
      *ppvObject = static_cast<ITfComposition*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }

  STDMETHODIMP_(ULONG) Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  }

  STDMETHODIMP GetRange(ITfRange** range) override {
    if (!range) return E_POINTER;
    *range = nullptr;
    if (FAILED(get_range_result)) return get_range_result;
    if (!range_) return E_NOTIMPL;
    range_->AddRef();
    *range = range_;
    return S_OK;
  }

  STDMETHODIMP ShiftStart(TfEditCookie, ITfRange*) override { return E_NOTIMPL; }

  STDMETHODIMP ShiftEnd(TfEditCookie, ITfRange*) override { return E_NOTIMPL; }

  STDMETHODIMP EndComposition(TfEditCookie) override {
    ++end_count;
    return end_result;
  }

  int end_count{0};
  HRESULT end_result{S_OK};
  ITfRange* range_{nullptr};
  HRESULT get_range_result{S_OK};

 private:
  LONG ref_count_{1};
};

class DocumentRange;
struct BracketDocument {
  std::wstring text;
  LONG start{0};
  LONG end{0};
  int writes{0};
  // The range of the started composition: like TSF's, it follows a write
  // through another range that replaces text up to its end (DEV-1806).
  DocumentRange* composition_range{nullptr};
  bool composition_follows_writes{true};  // false models a store whose anchor stays put.
  std::vector<std::string> reading_order;
  int composition_shift_ends{0};
  LONG last_write_start{-1};
  std::wstring last_write_text;
  std::optional<std::chrono::steady_clock::time_point> write_time;
  bool fail_read{false};
  bool fail_write{false};
  bool short_shift{false};
  bool fail_clone{false};
  // A store that keeps a write changed (cut or normalized), as some do.
  std::function<std::wstring(std::wstring)> transform_write;
};

class DocumentRange final : public FakeRange {
 public:
  DocumentRange(std::shared_ptr<BracketDocument> doc, LONG first, LONG last,
                ITfContext* context = nullptr)
      : document(std::move(doc)), start(first), end(last), context_(context) {}
  STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG remaining = --references_;
    if (!remaining) delete this;
    return remaining;
  }
  STDMETHODIMP GetText(TfEditCookie, DWORD flags, WCHAR* text, ULONG capacity,
                       ULONG* count) override {
    *count = 0;
    if (document->fail_read) return E_FAIL;
    const LONG document_end = static_cast<LONG>(document->text.size());
    const LONG readable_start = std::clamp(start, 0L, document_end);
    const LONG readable_end = std::clamp(end, readable_start, document_end);
    *count = std::min(capacity, static_cast<ULONG>(readable_end - readable_start));
    std::copy_n(document->text.data() + readable_start, *count, text);
    if (flags & TF_TF_MOVESTART) start = readable_start + static_cast<LONG>(*count);
    return S_OK;
  }
  STDMETHODIMP SetText(TfEditCookie, DWORD, const WCHAR* written, LONG written_length) override {
    if (document->fail_write) return E_FAIL;
    std::wstring kept(written, static_cast<size_t>(written_length));
    if (document->transform_write) kept = document->transform_write(std::move(kept));
    const WCHAR* text = kept.data();
    const LONG length = static_cast<LONG>(kept.size());
    ++document->writes;
    document->last_write_start = start;
    document->last_write_text.assign(text, static_cast<size_t>(length));
    document->text.replace(static_cast<size_t>(start), static_cast<size_t>(end - start), text,
                           static_cast<size_t>(length));
    // The caret cannot stay past the end of a text that got shorter.
    const LONG text_end = static_cast<LONG>(document->text.size());
    document->start = std::min(document->start, text_end);
    document->end = std::min(document->end, text_end);
    if (document->write_time) document->write_time = std::chrono::steady_clock::now();
    DocumentRange* composition = document->composition_range;
    if (document->composition_follows_writes && composition && composition != this && start < end &&
        composition->start <= start && composition->end == end)
      composition->end = start + length;
    end = start + length;
    return S_OK;
  }
  STDMETHODIMP IsEmpty(TfEditCookie, BOOL* empty) override {
    *empty = start == end;
    return S_OK;
  }
  STDMETHODIMP Collapse(TfEditCookie, TfAnchor anchor) override {
    if (anchor == TF_ANCHOR_START)
      end = start;
    else
      start = end;
    return S_OK;
  }
  STDMETHODIMP ShiftStart(TfEditCookie, LONG amount, LONG* shifted, const TF_HALTCOND*) override {
    const LONG next = document->short_shift ? start
                                            : std::clamp(start + amount, 0L,
                                                         static_cast<LONG>(document->text.size()));
    *shifted = next - start;
    start = next;
    end = std::max(start, end);
    return S_OK;
  }
  STDMETHODIMP ShiftEnd(TfEditCookie, LONG amount, LONG* shifted, const TF_HALTCOND*) override {
    const LONG next = document->short_shift
                          ? end
                          : std::clamp(end + amount, 0L, static_cast<LONG>(document->text.size()));
    *shifted = next - end;
    end = next;
    start = std::min(start, end);
    return S_OK;
  }
  STDMETHODIMP Clone(ITfRange** copy) override {
    if (document->fail_clone) {
      *copy = nullptr;
      return E_FAIL;
    }
    *copy = new DocumentRange(document, start, end, context_);
    return S_OK;
  }
  STDMETHODIMP IsEqualStart(TfEditCookie, ITfRange* other, TfAnchor anchor, BOOL* equal) override {
    if (!other || !equal) return E_INVALIDARG;
    const auto* range = static_cast<const DocumentRange*>(other);
    *equal = start == (anchor == TF_ANCHOR_START ? range->start : range->end) ? TRUE : FALSE;
    return S_OK;
  }
  STDMETHODIMP IsEqualEnd(TfEditCookie, ITfRange* other, TfAnchor anchor, BOOL* equal) override {
    if (!other || !equal) return E_INVALIDARG;
    const auto* range = static_cast<const DocumentRange*>(other);
    const LONG endpoint = anchor == TF_ANCHOR_START ? range->start : range->end;
    *equal = document == range->document && end == endpoint ? TRUE : FALSE;
    return S_OK;
  }
  STDMETHODIMP CompareEnd(TfEditCookie, ITfRange* other, TfAnchor anchor, LONG* result) override {
    if (!other || !result) return E_INVALIDARG;
    const auto* range = static_cast<const DocumentRange*>(other);
    if (document != range->document) return E_INVALIDARG;
    const LONG endpoint = anchor == TF_ANCHOR_START ? range->start : range->end;
    *result = end < endpoint ? -1 : end > endpoint ? 1 : 0;
    return S_OK;
  }
  STDMETHODIMP GetContext(ITfContext** out) override {
    if (!out) return E_POINTER;
    *out = context_;
    if (!context_) return E_FAIL;
    context_->AddRef();
    return S_OK;
  }
  std::shared_ptr<BracketDocument> document;
  LONG start;
  LONG end;

 private:
  ITfContext* context_;
  ULONG references_{1};
};

class DocumentComposition final : public FakeComposition {
 public:
  DocumentComposition(ITfRange* range, ITfCompositionSink* sink) : sink_(sink) {
    range_ = range;
    range_->AddRef();
    sink_->AddRef();
    auto* document_range = static_cast<DocumentRange*>(range);
    document_ = document_range->document;
    document_->composition_range = document_range;
  }
  ~DocumentComposition() {
    if (document_->composition_range == static_cast<DocumentRange*>(range_))
      document_->composition_range = nullptr;
    range_->Release();
    sink_->Release();
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG remaining = --references_;
    if (!remaining) delete this;
    return remaining;
  }
  STDMETHODIMP EndComposition(TfEditCookie cookie) override {
    document_->reading_order.push_back("end");
    if (FAILED(end_result)) return end_result;
    if (!notify_owner_end) return S_OK;
    return sink_->OnCompositionTerminated(cookie, this);
  }
  STDMETHODIMP ShiftEnd(TfEditCookie, ITfRange* range) override {
    if (!range) return E_INVALIDARG;
    ++document_->composition_shift_ends;
    static_cast<DocumentRange*>(range_)->end = static_cast<DocumentRange*>(range)->end;
    return S_OK;
  }
  // The text before the new start leaves the composition, as TSF's does; a
  // start past the end fails (ITfComposition::ShiftStart).
  STDMETHODIMP ShiftStart(TfEditCookie, ITfRange* range) override {
    if (!range) return E_INVALIDARG;
    document_->reading_order.push_back("shift");
    if (FAILED(shift_start_result)) return shift_start_result;
    auto* own = static_cast<DocumentRange*>(range_);
    const LONG start = static_cast<DocumentRange*>(range)->start;
    if (start > own->end) return E_INVALIDARG;
    own->start = start;
    return S_OK;
  }
  // TSF need not call OnCompositionTerminated when the owner ends its own
  // composition; false models that, so lifecycle cleanup does not run.
  bool notify_owner_end{true};
  // A host that refuses to move the composition's start.
  HRESULT shift_start_result{S_OK};

 private:
  ITfCompositionSink* sink_;
  std::shared_ptr<BracketDocument> document_;
  ULONG references_{1};
};

// GUID_PROP_ATTRIBUTE as each preedit update sets it, in document offsets
// (tsf-deep-integration-spec §5.3).
struct PreeditAttributeWrite {
  LONG start;
  LONG end;
  TfGuidAtom atom;
  friend bool operator==(const PreeditAttributeWrite&, const PreeditAttributeWrite&) = default;
};

// A SetValue or a Clear, in the order the TIP made them (DEV-1954).
struct PreeditAttributeOperation {
  bool clear;
  LONG start;
  LONG end;
};

class PreeditAttributeRecorder : public ITfProperty {
 public:
  STDMETHODIMP QueryInterface(REFIID, void** object) override {
    if (object) *object = nullptr;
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
    if (!range || !value || value->vt != VT_I4) return E_INVALIDARG;
    const auto* document_range = static_cast<const DocumentRange*>(range);
    writes.push_back(
        {document_range->start, document_range->end, static_cast<TfGuidAtom>(value->lVal)});
    operations.push_back({false, document_range->start, document_range->end});
    return S_OK;
  }
  STDMETHODIMP Clear(TfEditCookie, ITfRange* range) override {
    if (!range) return E_INVALIDARG;
    if (FAILED(clear_result)) {
      ++refused_clears;
      return clear_result;
    }
    const auto* document_range = static_cast<const DocumentRange*>(range);
    operations.push_back({true, document_range->start, document_range->end});
    return S_OK;
  }

  std::vector<PreeditAttributeWrite> writes;
  std::vector<PreeditAttributeOperation> operations;
  // A host that refuses the write (DEV-2065); a refused Clear is only counted.
  HRESULT clear_result{S_OK};
  int refused_clears{0};
};

class ReadingRecorder : public PreeditAttributeRecorder {
 public:
  struct Write {
    LONG start;
    LONG end;
    std::wstring value;
    bool operator==(const Write&) const = default;
  };
  BracketDocument* document{};
  HRESULT set_result{S_OK};
  std::vector<Write> readings;
  STDMETHODIMP SetValue(TfEditCookie, ITfRange* range, const VARIANT* value) override {
    if (!range || !value || value->vt != VT_BSTR || !value->bstrVal) return E_INVALIDARG;
    const auto* slice = static_cast<DocumentRange*>(range);
    document->reading_order.push_back("set");
    readings.push_back(
        {slice->start, slice->end, std::wstring(value->bstrVal, SysStringLen(value->bstrVal))});
    return set_result;
  }
};

class DocumentContext : public NoopContext, public ITfContextComposition {
 public:
  STDMETHODIMP QueryInterface(REFIID iid, void** object) override {
    if (!object) return E_POINTER;
    if (iid == IID_ITfContextComposition) {
      *object = static_cast<ITfContextComposition*>(this);
      AddRef();
      return S_OK;
    }
    return NoopContext::QueryInterface(iid, object);
  }
  STDMETHODIMP_(ULONG) AddRef() override { return NoopContext::AddRef(); }
  STDMETHODIMP_(ULONG) Release() override { return NoopContext::Release(); }
  STDMETHODIMP RequestEditSession(TfClientId id, ITfEditSession* session, DWORD flags,
                                  HRESULT* result) override {
    if ((flags & TF_ES_READWRITE) == TF_ES_READWRITE && (flags & TF_ES_ASYNC))
      ++async_write_requests;
    if ((flags & TF_ES_READWRITE) == TF_ES_READ && reject_read) {
      *result = TF_E_SYNCHRONOUS;
      return S_OK;
    }
    if ((flags & TF_ES_READWRITE) == TF_ES_READWRITE && reject_write) {
      *result = TS_E_READONLY;
      return S_OK;
    }
    // An app that refuses every write lock, the async ones too, so a refused
    // commit waits for the next key alone, as the tests written before DEV-2350
    // expect. Real TSF queues an async request instead: refuse_sync_write below
    // is Word's refusal of the sync lock, with the async session queued.
    if ((flags & TF_ES_READWRITE) == TF_ES_READWRITE && lock_write) {
      *result = TF_E_SYNCHRONOUS;
      return S_OK;
    }
    if ((flags & TF_ES_READWRITE) == TF_ES_READWRITE && refuse_sync_write && (flags & TF_ES_SYNC)) {
      *result = TF_E_SYNCHRONOUS;
      return S_OK;
    }
    if ((flags & TF_ES_READWRITE) == TF_ES_READWRITE &&
        (defer_write_callback || refuse_sync_write)) {
      // Queued like TF_S_ASYNC; the test runs it later with RunDeferredWrite.
      session->AddRef();
      deferred_writes.push_back(session);
      *result = TF_S_ASYNC;
      return S_OK;
    }
    run_edit_session =
        !skip_callback && !((flags & TF_ES_READWRITE) == TF_ES_READWRITE && skip_write_callback);
    if ((flags & TF_ES_READWRITE) == TF_ES_READWRITE && before_write) {
      auto callback = std::move(before_write);
      before_write = {};
      callback();
    }
    return NoopContext::RequestEditSession(id, session, flags, result);
  }
  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION* selection,
                            ULONG* fetched) override {
    selection->range = new DocumentRange(document, document->start, document->end, this);
    selection->style = {};
    *fetched = 1;
    return S_OK;
  }
  STDMETHODIMP SetSelection(TfEditCookie, ULONG, const TF_SELECTION* selection) override {
    if (FAILED(set_selection_result)) return set_selection_result;
    const auto* range = static_cast<const DocumentRange*>(selection->range);
    document->start = range->start;
    document->end = range->end;
    return S_OK;
  }
  STDMETHODIMP StartComposition(TfEditCookie, ITfRange* range, ITfCompositionSink* sink,
                                ITfComposition** composition) override {
    auto* started = new DocumentComposition(range, sink);
    started->notify_owner_end = notify_owner_end;
    ++started_compositions;
    *composition = started;
    return S_OK;
  }
  STDMETHODIMP EnumCompositions(IEnumITfCompositionView**) override { return E_NOTIMPL; }
  STDMETHODIMP FindComposition(TfEditCookie, ITfRange*, IEnumITfCompositionView**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP TakeOwnership(TfEditCookie, ITfCompositionView*, ITfCompositionSink*,
                             ITfComposition**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP GetProperty(REFGUID guid, ITfProperty** property) override {
    if (!property) return E_INVALIDARG;
    *property = nullptr;
    if (guid == GUID_PROP_READING) {
      ++reading_requests;
      if (!reading_property) return E_FAIL;
      reading_property.Get()->AddRef();
      *property = reading_property.Get();
      return S_OK;
    }
    if (guid != GUID_PROP_ATTRIBUTE || !attribute_property) return E_NOTIMPL;
    attribute_property->AddRef();
    *property = attribute_property;
    return S_OK;
  }
  HRESULT RunDeferredWrites() {
    HRESULT hr = S_OK;
    for (ITfEditSession* session : std::exchange(deferred_writes, {})) {
      const HRESULT session_hr = session->DoEditSession(edit_cookie);
      if (FAILED(session_hr)) hr = session_hr;
      session->Release();
    }
    return hr;
  }
  std::shared_ptr<BracketDocument> document = std::make_shared<BracketDocument>();
  bool reject_read{false};
  bool reject_write{false};
  // A sync write lock the document cannot grant now (TF_E_SYNCHRONOUS).
  bool lock_write{false};
  // Word outside its own key callback: a sync write lock is refused
  // (TF_E_SYNCHRONOUS) and any other write session is queued.
  bool refuse_sync_write{false};
  // Write sessions asked for with TF_ES_ASYNC, whatever their outcome.
  int async_write_requests{0};
  bool skip_callback{false};
  bool skip_write_callback{false};
  bool defer_write_callback{false};
  bool notify_owner_end{true};  // Copied to each started DocumentComposition.
  int started_compositions{0};
  std::vector<ITfEditSession*> deferred_writes;
  std::function<void()> before_write;
  // GUID_PROP_ATTRIBUTE; without it GetProperty fails as before.
  int reading_requests{0};
  Microsoft::WRL::ComPtr<ReadingRecorder> reading_property;
  ITfProperty* attribute_property{nullptr};
};

// The deferred-session tests give TSF fakes their own COM lifetime.
template <typename Fake>
class HeapComFake final : public Fake {
 public:
  STDMETHODIMP_(ULONG) AddRef() override { return ++heap_ref_count_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG remaining = --heap_ref_count_;
    if (remaining == 0) delete this;
    return remaining;
  }

 private:
  ULONG heap_ref_count_{1};
};

}  // namespace azookey::tsf::test
