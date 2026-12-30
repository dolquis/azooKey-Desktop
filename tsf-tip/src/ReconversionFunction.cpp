#include "azookey/tsf/ReconversionFunction.h"

#include <OleAuto.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <memory>
#include <new>
#include <utility>

#include "azookey/tsf/TipRuntimeLog.h"

namespace azookey::tsf {
namespace {

// Records why a reconversion step stopped. Never logs the selected text.
void LogStage(std::string_view stage, std::string_view result, HRESULT hr = S_OK,
              uint64_t count = 0) noexcept {
  try {
    TipRuntimeLog(TipRuntimeLogger(), logging::RuntimeLogLevel::Info, "reconversion",
                  {{"stage", logging::RuntimeLogSafeText(std::string(stage))},
                   {"result", logging::RuntimeLogSafeText(std::string(result))},
                   {"hr", static_cast<int64_t>(hr)},
                   {"count", count}});
  } catch (...) {
  }
}

// The range's extent from the active view, as the composition path reads it.
// Anything but S_OK with a non-empty rect, TS_E_NOLAYOUT included, is no extent.
ReconversionTextExtent ReadTextExtent(ITfContext* context, ITfRange* range, TfEditCookie cookie) {
  ReconversionTextExtent extent;
  Microsoft::WRL::ComPtr<ITfContextView> view;
  if (FAILED(context->GetActiveView(&view)) || !view) return extent;
  RECT rect{};
  BOOL clipped = FALSE;
  if (view->GetTextExt(cookie, range, &rect, &clipped) != S_OK || rect.right <= rect.left ||
      rect.bottom <= rect.top)
    return extent;
  extent.valid = true;
  extent.rect = rect;
  HWND window = nullptr;
  if (SUCCEEDED(view->GetWnd(&window))) extent.window = window;
  return extent;
}

template <typename Interface>
class RefCounted : public Interface {
 public:
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&ref_count_));
    if (!count) delete this;
    return count;
  }

 protected:
  virtual ~RefCounted() = default;

 private:
  LONG ref_count_{1};
};

class CandidateString final : public RefCounted<ITfCandidateString> {
 public:
  CandidateString(std::wstring value, ULONG index) : value_(std::move(value)), index_(index) {}

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfCandidateString) return E_NOINTERFACE;
    *out = static_cast<ITfCandidateString*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP GetString(BSTR* out) override {
    if (!out) return E_INVALIDARG;
    *out = SysAllocStringLen(value_.data(), static_cast<UINT>(value_.size()));
    return *out ? S_OK : E_OUTOFMEMORY;
  }
  STDMETHODIMP GetIndex(ULONG* out) override {
    if (!out) return E_INVALIDARG;
    *out = index_;
    return S_OK;
  }

 private:
  std::wstring value_;
  ULONG index_;
};

using CandidateValues = std::shared_ptr<const std::vector<std::wstring>>;

HRESULT ReplaceCandidate(ITfRange* range, TfClientId client_id, const std::wstring& original,
                         const std::wstring& replacement);

HRESULT MakeCandidate(const CandidateValues& values, ULONG index, ITfCandidateString** out) {
  if (!out) return E_INVALIDARG;
  *out = nullptr;
  if (index >= values->size()) return E_FAIL;
  auto* candidate = new (std::nothrow) CandidateString((*values)[index], index);
  if (!candidate) return E_OUTOFMEMORY;
  *out = candidate;
  return S_OK;
}

class CandidateEnum final : public RefCounted<IEnumTfCandidates> {
 public:
  CandidateEnum(CandidateValues values, ULONG index = 0)
      : values_(std::move(values)), index_(index) {}
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_IEnumTfCandidates) return E_NOINTERFACE;
    *out = static_cast<IEnumTfCandidates*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP Clone(IEnumTfCandidates** out) override {
    if (!out) return E_INVALIDARG;
    *out = new (std::nothrow) CandidateEnum(values_, index_);
    return *out ? S_OK : E_OUTOFMEMORY;
  }
  STDMETHODIMP Next(ULONG count, ITfCandidateString** out, ULONG* fetched) override {
    if (!fetched || (count && !out)) return E_INVALIDARG;
    *fetched = 0;
    try {
      while (*fetched < count && index_ < values_->size()) {
        HRESULT hr = MakeCandidate(values_, index_, &out[*fetched]);
        if (FAILED(hr)) return hr;
        ++index_;
        ++*fetched;
      }
      return *fetched == count ? S_OK : S_FALSE;
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("CandidateEnum::Next", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      LogComBoundaryException("CandidateEnum::Next", E_FAIL);
      return E_FAIL;
    }
  }
  STDMETHODIMP Reset() override {
    index_ = 0;
    return S_OK;
  }
  STDMETHODIMP Skip(ULONG count) override {
    const size_t remaining = values_->size() - index_;
    const size_t skipped = std::min<size_t>(remaining, count);
    index_ += static_cast<ULONG>(skipped);
    return skipped == count ? S_OK : S_FALSE;
  }

 private:
  CandidateValues values_;
  ULONG index_;
};

class CandidateList final : public RefCounted<ITfCandidateList> {
 public:
  CandidateList(CandidateValues values, ITfRange* range, TfClientId client_id,
                std::wstring original)
      : values_(std::move(values)),
        range_(range),
        client_id_(client_id),
        original_(std::move(original)) {
    range_->AddRef();
  }
  ~CandidateList() override { range_->Release(); }
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfCandidateList) return E_NOINTERFACE;
    *out = static_cast<ITfCandidateList*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP EnumCandidates(IEnumTfCandidates** out) override {
    if (!out) return E_INVALIDARG;
    *out = new (std::nothrow) CandidateEnum(values_);
    return *out ? S_OK : E_OUTOFMEMORY;
  }
  STDMETHODIMP GetCandidate(ULONG index, ITfCandidateString** out) override {
    try {
      return MakeCandidate(values_, index, out);
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("CandidateList::GetCandidate", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      LogComBoundaryException("CandidateList::GetCandidate", E_FAIL);
      return E_FAIL;
    }
  }
  STDMETHODIMP GetCandidateNum(ULONG* out) override {
    if (!out) return E_INVALIDARG;
    *out = static_cast<ULONG>(values_->size());
    return S_OK;
  }
  STDMETHODIMP SetResult(ULONG index, TfCandidateResult result) override {
    if (result == CAND_CANCELED) return S_OK;
    if (index >= values_->size()) return E_INVALIDARG;
    if (result == CAND_SELECTED) return S_OK;
    if (result != CAND_FINALIZED) return E_INVALIDARG;
    try {
      return ReplaceCandidate(range_, client_id_, original_, (*values_)[index]);
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("CandidateList::SetResult", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      LogComBoundaryException("CandidateList::SetResult", E_FAIL);
      return E_FAIL;
    }
  }

 private:
  CandidateValues values_;
  ITfRange* range_;
  TfClientId client_id_;
  std::wstring original_;
};

class FunctionEditSession final : public RefCounted<ITfEditSession> {
 public:
  explicit FunctionEditSession(std::function<HRESULT(TfEditCookie)> action)
      : action_(std::move(action)) {}
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfEditSession) return E_NOINTERFACE;
    *out = static_cast<ITfEditSession*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP DoEditSession(TfEditCookie cookie) override {
    try {
      return action_(cookie);
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("FunctionEditSession::DoEditSession", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      LogComBoundaryException("FunctionEditSession::DoEditSession", E_FAIL);
      return E_FAIL;
    }
  }

 private:
  std::function<HRESULT(TfEditCookie)> action_;
};

HRESULT WithEditSession(ITfRange* range, TfClientId client_id, DWORD flags,
                        const std::function<HRESULT(TfEditCookie)>& action) {
  ITfContext* context = nullptr;
  HRESULT hr = range->GetContext(&context);
  if (FAILED(hr)) return hr;
  if (!context) return E_FAIL;
  auto* edit = new (std::nothrow) FunctionEditSession(action);
  if (!edit) {
    context->Release();
    return E_OUTOFMEMORY;
  }
  HRESULT session_hr = E_FAIL;
  hr = context->RequestEditSession(client_id, edit, TF_ES_SYNC | flags, &session_hr);
  edit->Release();
  context->Release();
  if (FAILED(hr)) return hr;
  return session_hr == S_OK ? S_OK : (FAILED(session_hr) ? session_hr : E_FAIL);
}

HRESULT WithContextEditSession(ITfContext* context, TfClientId client_id, DWORD flags,
                               const std::function<HRESULT(TfEditCookie)>& action) {
  auto* edit = new (std::nothrow) FunctionEditSession(action);
  if (!edit) return E_OUTOFMEMORY;
  HRESULT session_hr = E_FAIL;
  const HRESULT hr = context->RequestEditSession(client_id, edit, TF_ES_SYNC | flags, &session_hr);
  edit->Release();
  if (FAILED(hr)) return hr;
  return session_hr == S_OK ? S_OK : (FAILED(session_hr) ? session_hr : E_FAIL);
}

HRESULT ReadSurface(ITfRange* range, TfEditCookie cookie, std::wstring& out,
                    size_t max_units = kMaxReconversionUnits) {
  out.clear();
  Microsoft::WRL::ComPtr<ITfRange> reader;
  HRESULT hr = range->Clone(&reader);
  if (FAILED(hr) || !reader) return FAILED(hr) ? hr : E_FAIL;
  while (true) {
    BOOL empty = FALSE;
    hr = reader->IsEmpty(cookie, &empty);
    if (FAILED(hr)) return hr;
    if (empty) return S_OK;
    if (out.size() >= max_units) return TF_E_NOCONVERSION;
    std::array<wchar_t, 64> buffer{};
    const ULONG capacity = static_cast<ULONG>((std::min)(buffer.size(), max_units - out.size()));
    ULONG length = 0;
    hr = reader->GetText(cookie, TF_TF_MOVESTART, buffer.data(), capacity, &length);
    if (FAILED(hr)) return hr;
    if (!length || length > capacity) return E_FAIL;
    out.append(buffer.data(), length);
  }
}

bool IsJapanese(wchar_t ch) {
  return (ch >= 0x3040 && ch <= 0x30ff) || (ch >= 0x3400 && ch <= 0x9fff) ||
         (ch >= 0xff66 && ch <= 0xff9f);
}

HRESULT ReadRangeSurface(ITfRange* range, TfClientId client_id, std::wstring& surface) {
  return WithEditSession(range, client_id, TF_ES_READ,
                         [&](TfEditCookie cookie) { return ReadSurface(range, cookie, surface); });
}

HRESULT RangesMatch(ITfRange* selected, ITfRange* expected, TfClientId client_id, bool& match) {
  match = false;
  return WithEditSession(selected, client_id, TF_ES_READ, [&](TfEditCookie cookie) {
    BOOL same_start = FALSE;
    HRESULT hr = selected->IsEqualStart(cookie, expected, TF_ANCHOR_START, &same_start);
    if (FAILED(hr)) return hr;
    if (!same_start) return S_OK;
    BOOL same_end = FALSE;
    hr = selected->IsEqualEnd(cookie, expected, TF_ANCHOR_END, &same_end);
    if (SUCCEEDED(hr)) match = same_end != FALSE;
    return hr;
  });
}

HRESULT ReplaceInSession(ITfRange* range, TfEditCookie cookie, const std::wstring& original,
                         const std::wstring& replacement,
                         size_t max_units = kMaxReconversionUnits) {
  std::wstring current;
  HRESULT hr = ReadSurface(range, cookie, current, max_units);
  if (FAILED(hr)) return hr;
  if (current != original) return TF_E_NOCONVERSION;
  if (replacement == original) return S_OK;
  return range->SetText(cookie, 0, replacement.data(), static_cast<LONG>(replacement.size()));
}

HRESULT ReplaceCandidate(ITfRange* range, TfClientId client_id, const std::wstring& original,
                         const std::wstring& replacement) {
  return WithEditSession(range, client_id, TF_ES_READWRITE, [&](TfEditCookie cookie) {
    return ReplaceInSession(range, cookie, original, replacement);
  });
}

// Remembers that the application ended the composition by itself.
class ReplacementCompositionSink final : public RefCounted<ITfCompositionSink> {
 public:
  explicit ReplacementCompositionSink(std::shared_ptr<bool> terminated)
      : terminated_(std::move(terminated)) {}
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfCompositionSink) return E_NOINTERFACE;
    *out = static_cast<ITfCompositionSink*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP OnCompositionTerminated(TfEditCookie, ITfComposition*) override {
    *terminated_ = true;
    return S_OK;
  }

 private:
  std::shared_ptr<bool> terminated_;
};

// What the sessions of one RequestCandidateReplacement share. A queued session
// outlives the call, so it owns what it uses.
struct CandidateReplacement {
  Microsoft::WRL::ComPtr<ITfContext> context;
  Microsoft::WRL::ComPtr<ITfRange> range;
  Microsoft::WRL::ComPtr<ITfRange> tip_selection;
  std::wstring original;
  std::wstring replacement;
  size_t max_units{kMaxReconversionUnits};
  CandidateReplacementGuard still_wanted;
  CandidateReplacementCallback done;
  bool queued{false};
  std::shared_ptr<TipRangeComposition> composition;

  HRESULT Replace(ITfRange* target, TfEditCookie cookie) const {
    return ReplaceInSession(target, cookie, original, replacement, max_units);
  }
};

// Replaces the text, or leaves state.composition over a range the TIP selected.
// A queued session replaces at once: the application may grant the next one
// under the same lock, where a composition would gain nothing.
HRESULT ReplaceOrCompose(CandidateReplacement& state, TfEditCookie cookie) {
  if (state.queued || state.replacement == state.original ||
      !IsTipSelection(state.range.Get(), state.tip_selection.Get(), cookie))
    return state.Replace(state.range.Get(), cookie);
  std::wstring current;
  const HRESULT hr = ReadSurface(state.range.Get(), cookie, current, state.max_units);
  if (FAILED(hr)) return hr;
  if (current != state.original) return TF_E_NOCONVERSION;
  return state.composition->Start(state.context.Get(), state.range.Get(), cookie);
}

// S_OK when the session ran now, TF_S_ASYNC while it is queued.
HRESULT RequestReplacementSession(ITfContext* context, TfClientId client_id, DWORD flags,
                                  std::function<void(TfEditCookie)> action) noexcept {
  try {
    auto ran = std::make_shared<bool>(false);
    auto* edit = new FunctionEditSession([ran, action = std::move(action)](TfEditCookie cookie) {
      *ran = true;
      action(cookie);
      return S_OK;
    });
    HRESULT session_hr = E_FAIL;
    const HRESULT hr =
        context->RequestEditSession(client_id, edit, flags | TF_ES_READWRITE, &session_hr);
    edit->Release();
    if (*ran) return S_OK;
    if (SUCCEEDED(hr) && session_hr == TF_S_ASYNC) return TF_S_ASYNC;
    return FAILED(hr) ? hr : (FAILED(session_hr) ? session_hr : E_FAIL);
  } catch (...) {
    LogComBoundaryException("RequestReplacementSession", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  }
}

}  // namespace

bool IsTipSelection(ITfRange* range, ITfRange* tip_selection, TfEditCookie cookie) {
  if (!tip_selection) return false;
  BOOL same_start = FALSE;
  BOOL same_end = FALSE;
  return SUCCEEDED(range->IsEqualStart(cookie, tip_selection, TF_ANCHOR_START, &same_start)) &&
         same_start &&
         SUCCEEDED(range->IsEqualEnd(cookie, tip_selection, TF_ANCHOR_END, &same_end)) && same_end;
}

bool IsCaretAtEnd(ITfRange* selection, ITfRange* range, TfEditCookie cookie) {
  if (!selection || !range) return false;
  BOOL empty = FALSE;
  BOOL at_end = FALSE;
  return SUCCEEDED(selection->IsEmpty(cookie, &empty)) && empty &&
         SUCCEEDED(selection->IsEqualEnd(cookie, range, TF_ANCHOR_END, &at_end)) && at_end;
}

bool HoldsText(ITfRange* range, const std::wstring& text, TfEditCookie cookie) {
  std::wstring current;
  return SUCCEEDED(ReadSurface(range, cookie, current)) && current == text;
}

bool ContainsJapanese(std::wstring_view text) {
  return std::any_of(text.begin(), text.end(), IsJapanese);
}

HRESULT TipRangeComposition::Start(ITfContext* context, ITfRange* range, TfEditCookie cookie) {
  terminated_ = std::make_shared<bool>(false);
  Microsoft::WRL::ComPtr<ReplacementCompositionSink> sink;
  sink.Attach(new (std::nothrow) ReplacementCompositionSink(terminated_));
  if (!sink) return E_OUTOFMEMORY;
  context_ = context;
  Microsoft::WRL::ComPtr<ITfContextComposition> composer;
  HRESULT hr = context_.As(&composer);
  if (SUCCEEDED(hr)) hr = composer->StartComposition(cookie, range, sink.Get(), &composition_);
  // S_OK without a composition is the application's refusal.
  if (SUCCEEDED(hr) && !composition_) hr = E_FAIL;
  LogStage(stage_, FAILED(hr) ? "not_started" : "started", hr);
  return hr;
}

HRESULT TipRangeComposition::Underline(TfEditCookie cookie, LONG length,
                                       const TfGuidAtom (&atoms)[kDisplayAttributeKindCount]) {
  if (!composition_) return E_UNEXPECTED;
  Microsoft::WRL::ComPtr<ITfRange> range;
  HRESULT hr = composition_->GetRange(&range);
  if (SUCCEEDED(hr) && !range) hr = E_FAIL;
  if (SUCCEEDED(hr)) hr = context_->GetProperty(GUID_PROP_ATTRIBUTE, &attribute_);
  if (SUCCEEDED(hr) && !attribute_) hr = E_FAIL;
  if (FAILED(hr)) return hr;
  return ApplyDisplayAttributes(cookie, attribute_.Get(), range.Get(),
                                {{0, length, DisplayAttributeKind::FocusedSegment}}, atoms);
}

bool TipRangeComposition::SelectionStillTips(ITfRange* range, TfEditCookie cookie) const {
  TF_SELECTION selection{};
  ULONG fetched = 0;
  const HRESULT hr = context_->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &fetched);
  Microsoft::WRL::ComPtr<ITfRange> selected;
  selected.Attach(selection.range);
  // Unread counts as the TIP's: a selection left elsewhere loses text in Chromium.
  if (FAILED(hr) || fetched != 1 || !selected) return true;
  return IsTipSelection(selected.Get(), range, cookie);
}

HRESULT TipRangeComposition::Finish(TfEditCookie cookie,
                                    const std::function<HRESULT(ITfRange*)>& write) {
  const auto composition = std::move(composition_);
  if (!composition) return E_UNEXPECTED;
  // Once the application ended it, a plain SetText could land elsewhere.
  if (*terminated_) {
    LogStage(stage_, "terminated");
    return E_FAIL;
  }
  Microsoft::WRL::ComPtr<ITfRange> range;
  HRESULT hr = composition->GetRange(&range);
  if (SUCCEEDED(hr) && !range) hr = E_FAIL;
  if (FAILED(hr)) {
    LogStage(stage_, "no_range", hr);
    (void)composition->EndComposition(cookie);
    return hr;
  }
  const bool selection_is_tips = SelectionStillTips(range.Get(), cookie);
  hr = E_ABORT;
  if (write) {
    // Whatever happens to the text, the composition ends below.
    try {
      hr = write(range.Get());
    } catch (const std::bad_alloc&) {
      hr = E_OUTOFMEMORY;
    }
  }
  // Chromium keeps an ended composition's text up to the selection's end, and
  // reports the TIP's selection as long as the composition stands. Elsewhere the
  // user may have moved it since, and an unwritten range must not take it back.
  Microsoft::WRL::ComPtr<ITfRange> selected;
  if ((SUCCEEDED(hr) || selection_is_tips) && SUCCEEDED(range->Clone(&selected)) && selected &&
      (leave_ == Leave::Range || SUCCEEDED(selected->Collapse(cookie, TF_ANCHOR_END)))) {
    TF_SELECTION selection{};
    selection.range = selected.Get();
    selection.style.ase = TF_AE_END;
    (void)context_->SetSelection(cookie, 1, &selection);
  }
  if (attribute_) (void)ClearDisplayAttributes(cookie, attribute_.Get(), range.Get());
  const HRESULT end_hr = composition->EndComposition(cookie);
  LogStage(stage_, FAILED(end_hr) ? "end_failed" : "ended", end_hr);
  return hr;
}

HRESULT TipRangeComposition::RequestEnd(
    std::shared_ptr<TipRangeComposition> composition, TfClientId client_id, DWORD flags,
    std::function<void(HRESULT hr, TfEditCookie cookie)> ended) noexcept {
  if (!composition || !composition->standing()) return S_OK;
  if (!composition->alive()) {
    LogStage(composition->stage_, "terminated");
    composition->composition_.Reset();
    return S_OK;
  }
  composition->end_requested_ = true;
  HRESULT hr = E_OUTOFMEMORY;
  try {
    const auto context = composition->context_;
    hr = RequestReplacementSession(context.Get(), client_id, flags,
                                   [composition, ended = std::move(ended)](auto cookie) {
                                     const HRESULT end_hr = composition->Finish(cookie, nullptr);
                                     if (ended) ended(end_hr, cookie);
                                   });
  } catch (...) {
    LogComBoundaryException("TipRangeComposition::RequestEnd", E_OUTOFMEMORY);
  }
  if (FAILED(hr)) LogStage(composition->stage_, "not_ended", hr);
  return hr;
}

HRESULT RequestCandidateReplacement(ITfRange* range, TfClientId client_id, std::wstring original,
                                    std::wstring replacement,
                                    CandidateReplacementGuard still_wanted,
                                    CandidateReplacementCallback done, ITfRange* tip_selection,
                                    size_t max_units, std::shared_ptr<TipRangeComposition> mark) {
  if (!range || !still_wanted || !done) return E_INVALIDARG;
  try {
    auto state = std::make_shared<CandidateReplacement>();
    HRESULT hr = range->GetContext(&state->context);
    if (FAILED(hr)) return hr;
    if (!state->context) return E_FAIL;
    state->range = range;
    state->tip_selection = tip_selection;
    state->original = std::move(original);
    state->replacement = std::move(replacement);
    state->still_wanted = std::move(still_wanted);
    state->done = std::move(done);
    state->max_units = max_units;
    ITfContext* context = state->context.Get();
    if (mark) {
      state->composition = std::move(mark);
    } else {
      state->composition =
          std::make_shared<TipRangeComposition>(TipRangeComposition::Leave::CaretAtEnd);
      hr = RequestReplacementSession(context, client_id, TF_ES_ASYNCDONTCARE, [state](auto cookie) {
        const HRESULT replace_hr =
            state->still_wanted() ? ReplaceOrCompose(*state, cookie) : E_ABORT;
        if (!state->composition->standing()) state->done(replace_hr, cookie);
      });
      state->queued = hr == TF_S_ASYNC;
      if (!state->composition->standing()) return hr;
    }
    const HRESULT finish_hr =
        RequestReplacementSession(context, client_id, TF_ES_ASYNCDONTCARE, [state](auto cookie) {
          const HRESULT replace_hr = state->composition->Finish(cookie, [&](ITfRange* target) {
            if (!state->still_wanted()) return E_ABORT;
            // A mark may stand over another range with the same text.
            if (!IsTipSelection(state->range.Get(), target, cookie)) return TF_E_NOCONVERSION;
            return state->Replace(target, cookie);
          });
          state->done(replace_hr, cookie);
        });
    if (FAILED(finish_hr)) (void)TipRangeComposition::RequestEnd(state->composition, client_id);
    return finish_hr;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("RequestCandidateReplacement", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("RequestCandidateReplacement", E_FAIL);
    return E_FAIL;
  }
}

ReconversionFunction::ReconversionFunction(TfClientId client_id,
                                           ReconversionCandidateProvider provider)
    : client_id_(client_id), provider_(std::move(provider)) {}

STDMETHODIMP ReconversionFunction::QueryInterface(REFIID iid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (iid == IID_IUnknown || iid == IID_ITfFunction || iid == IID_ITfFnReconversion)
    *out = static_cast<ITfFnReconversion*>(this);
  else
    return E_NOINTERFACE;
  AddRef();
  return S_OK;
}

STDMETHODIMP_(ULONG) ReconversionFunction::AddRef() {
  return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
}

STDMETHODIMP_(ULONG) ReconversionFunction::Release() {
  const ULONG count = static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  if (!count) delete this;
  return count;
}

STDMETHODIMP ReconversionFunction::GetDisplayName(BSTR* name) {
  if (!name) return E_INVALIDARG;
  *name = SysAllocString(L"azooKey Reconversion");
  return *name ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP ReconversionFunction::QueryRange(ITfRange* range, ITfRange** new_range,
                                              BOOL* convertible) {
  if (!convertible || !range) return E_INVALIDARG;
  *convertible = FALSE;
  if (new_range) *new_range = nullptr;
  ITfRange* result = nullptr;
  try {
    const HRESULT hr = WithEditSession(range, client_id_, TF_ES_READ, [&](TfEditCookie cookie) {
      HRESULT clone_hr = range->Clone(&result);
      if (FAILED(clone_hr)) return clone_hr;
      if (!result) return E_FAIL;
      BOOL empty = FALSE;
      clone_hr = result->IsEmpty(cookie, &empty);
      if (FAILED(clone_hr)) return clone_hr;
      if (empty) {
        LONG left = 0, right = 0;
        clone_hr = result->ShiftStart(cookie, -8, &left, nullptr);
        if (FAILED(clone_hr)) return clone_hr;
        clone_hr = result->ShiftEnd(cookie, 8, &right, nullptr);
        if (FAILED(clone_hr)) return clone_hr;
        std::wstring text;
        clone_hr = ReadSurface(result, cookie, text);
        if (FAILED(clone_hr)) return clone_hr;
        const size_t caret = static_cast<size_t>(-left);
        if (caret > text.size()) return E_FAIL;
        size_t begin = caret;
        size_t end = caret;
        while (begin && IsJapanese(text[begin - 1])) --begin;
        while (end < text.size() && IsJapanese(text[end])) ++end;
        if (begin == end) return S_OK;
        LONG moved = 0;
        clone_hr = result->ShiftStart(cookie, static_cast<LONG>(begin), &moved, nullptr);
        if (FAILED(clone_hr)) return clone_hr;
        clone_hr = result->ShiftEnd(cookie, -static_cast<LONG>(text.size() - end), &moved, nullptr);
        if (FAILED(clone_hr)) return clone_hr;
      } else {
        std::wstring text;
        clone_hr = ReadSurface(result, cookie, text);
        if (FAILED(clone_hr)) return clone_hr;
        if (!ContainsJapanese(text)) return S_OK;
      }
      *convertible = TRUE;
      return S_OK;
    });
    LogStage("query_range", FAILED(hr) ? "error" : (*convertible ? "convertible" : "no_japanese"),
             hr);
    if (FAILED(hr) || !*convertible) {
      if (result) result->Release();
      return hr;
    }
    if (new_range)
      *new_range = result;
    else
      result->Release();
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("ReconversionFunction::QueryRange", E_OUTOFMEMORY);
    if (result) result->Release();
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("ReconversionFunction::QueryRange", E_FAIL);
    if (result) result->Release();
    return E_FAIL;
  }
}

STDMETHODIMP ReconversionFunction::GetReconversion(ITfRange* range, ITfCandidateList** candidates) {
  if (!range || !candidates) return E_INVALIDARG;
  *candidates = nullptr;
  try {
    std::wstring surface;
    HRESULT hr = ReadRangeSurface(range, client_id_, surface);
    if (FAILED(hr)) {
      LogStage("get_reconversion", "read_failed", hr);
      return hr;
    }
    return BuildCandidateList(range, std::move(surface), candidates, "get_reconversion");
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("ReconversionFunction::GetReconversion", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("ReconversionFunction::GetReconversion", E_FAIL);
    return E_FAIL;
  }
}

HRESULT ReconversionFunction::BuildCandidateList(ITfRange* range, std::wstring surface,
                                                 ITfCandidateList** candidates, const char* stage) {
  if (surface.empty() || !provider_) {
    LogStage(stage, surface.empty() ? "empty_surface" : "no_provider");
    return TF_E_NOCONVERSION;
  }
  std::vector<std::wstring> values;
  const HRESULT hr = provider_(range, surface, values);
  if (FAILED(hr) || values.empty()) {
    LogStage(stage, FAILED(hr) ? "provider_failed" : "no_candidates", hr);
    return FAILED(hr) ? hr : TF_E_NOCONVERSION;
  }
  const uint64_t count = values.size();
  auto snapshot = std::make_shared<const std::vector<std::wstring>>(std::move(values));
  *candidates =
      new (std::nothrow) CandidateList(std::move(snapshot), range, client_id_, std::move(surface));
  LogStage(stage, *candidates ? "ok" : "out_of_memory", S_OK, count);
  return *candidates ? S_OK : E_OUTOFMEMORY;
}

HRESULT ReconversionFunction::RequestReconversion(ITfRange* range, ReconversionListCallback done) {
  if (!range || !done) return E_INVALIDARG;
  try {
    Microsoft::WRL::ComPtr<ITfContext> context;
    HRESULT hr = range->GetContext(&context);
    if (FAILED(hr)) return hr;
    if (!context) return E_FAIL;
    // A queued session outlives this call, so it owns what it uses.
    auto ran = std::make_shared<bool>(false);
    Microsoft::WRL::ComPtr<ReconversionFunction> self(this);
    Microsoft::WRL::ComPtr<ITfRange> target(range);
    auto* edit = new (std::nothrow) FunctionEditSession(
        [self, context, target, ran, done = std::move(done)](TfEditCookie cookie) {
          *ran = true;
          std::wstring surface;
          ITfCandidateList* list = nullptr;
          ReconversionTextExtent extent;
          HRESULT list_hr = ReadSurface(target.Get(), cookie, surface);
          if (FAILED(list_hr)) {
            LogStage("request_reconversion", "read_failed", list_hr);
          } else {
            list_hr = self->BuildCandidateList(target.Get(), std::move(surface), &list,
                                               "request_reconversion");
            // DEV-1937: the candidate window anchors on the range, not the caret
            // or the cursor, which a context menu leaves on its item.
            if (SUCCEEDED(list_hr)) extent = ReadTextExtent(context.Get(), target.Get(), cookie);
          }
          done(list_hr, list, extent);
          if (list) list->Release();
          return S_OK;
        });
    if (!edit) return E_OUTOFMEMORY;
    HRESULT session_hr = E_FAIL;
    hr = context->RequestEditSession(client_id_, edit, TF_ES_ASYNCDONTCARE | TF_ES_READ,
                                     &session_hr);
    edit->Release();
    if (*ran) return S_OK;
    if (SUCCEEDED(hr) && session_hr == TF_S_ASYNC) {
      LogStage("request_reconversion", "queued", session_hr);
      return TF_S_ASYNC;
    }
    const HRESULT failure = FAILED(hr) ? hr : (FAILED(session_hr) ? session_hr : E_FAIL);
    LogStage("request_reconversion", "session_failed", failure);
    return failure;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("ReconversionFunction::RequestReconversion", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("ReconversionFunction::RequestReconversion", E_FAIL);
    return E_FAIL;
  }
}

STDMETHODIMP ReconversionFunction::Reconvert(ITfRange* range) {
  if (!range) return E_INVALIDARG;
  try {
    std::wstring surface;
    HRESULT hr = ReadRangeSurface(range, client_id_, surface);
    if (FAILED(hr)) {
      LogStage("reconvert", "read_failed", hr);
      return hr;
    }
    if (surface.empty() || !provider_) {
      LogStage("reconvert", surface.empty() ? "empty_surface" : "no_provider");
      return TF_E_NOCONVERSION;
    }
    std::vector<std::wstring> candidates;
    hr = provider_(range, surface, candidates);
    if (FAILED(hr) || candidates.empty()) {
      LogStage("reconvert", FAILED(hr) ? "provider_failed" : "no_candidates", hr);
      return FAILED(hr) ? hr : TF_E_NOCONVERSION;
    }
    hr = ReplaceCandidate(range, client_id_, surface, candidates[0]);
    LogStage("reconvert",
             FAILED(hr) ? "replace_failed" : (candidates[0] == surface ? "unchanged" : "replaced"),
             hr, candidates.size());
    return hr;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("ReconversionFunction::Reconvert", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("ReconversionFunction::Reconvert", E_FAIL);
    return E_FAIL;
  }
}

HRESULT ReconversionFunction::ReconvertSelection(ITfContext* context) {
  ITfRange* target = nullptr;
  std::wstring surface;
  const HRESULT hr = CaptureSelection(context, &target, surface);
  if (FAILED(hr)) return hr;
  const HRESULT reconvert_hr = Reconvert(target);
  target->Release();
  return reconvert_hr;
}

HRESULT ReconversionFunction::CaptureSelection(ITfContext* context, ITfRange** range,
                                               std::wstring& surface, ITfRange* expected_range,
                                               ITfRange* left_range) {
  if (!context) return E_INVALIDARG;
  if (!range) return E_INVALIDARG;
  *range = nullptr;
  surface.clear();
  ITfRange* selection = nullptr;
  try {
    const HRESULT hr =
        WithContextEditSession(context, client_id_, TF_ES_READ, [&](TfEditCookie cookie) {
          TF_SELECTION selected{};
          ULONG fetched = 0;
          const HRESULT selection_hr =
              context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selected, &fetched);
          if (FAILED(selection_hr)) return selection_hr;
          if (fetched != 1 || !selected.range) return TF_E_NOCONVERSION;
          selection = selected.range;
          Microsoft::WRL::ComPtr<ITfRange> left;
          if (IsCaretAtEnd(selection, left_range, cookie) && SUCCEEDED(left_range->Clone(&left)) &&
              left) {
            selection->Release();
            selection = left.Detach();
          }
          return S_OK;
        });
    if (FAILED(hr)) {
      LogStage("capture_selection", hr == TF_E_NOCONVERSION ? "no_selection" : "session_failed",
               hr);
      return hr;
    }
    BOOL convertible = FALSE;
    const HRESULT query_hr = QueryRange(selection, range, &convertible);
    selection->Release();
    selection = nullptr;
    if (FAILED(query_hr)) return query_hr;
    if (!convertible || !*range) return TF_E_NOCONVERSION;
    if (expected_range) {
      bool match = false;
      const HRESULT match_hr = RangesMatch(*range, expected_range, client_id_, match);
      if (FAILED(match_hr) || !match) {
        LogStage("capture_selection", "range_mismatch", match_hr);
        (*range)->Release();
        *range = nullptr;
        return FAILED(match_hr) ? match_hr : TF_E_NOCONVERSION;
      }
    }
    const HRESULT read_hr = ReadRangeSurface(*range, client_id_, surface);
    if (FAILED(read_hr) || surface.empty()) {
      LogStage("capture_selection", "read_failed", read_hr);
      (*range)->Release();
      *range = nullptr;
      return FAILED(read_hr) ? read_hr : TF_E_NOCONVERSION;
    }
    LogStage("capture_selection", "ok", S_OK, surface.size());
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("ReconversionFunction::CaptureSelection", E_OUTOFMEMORY);
    if (selection) selection->Release();
    if (*range) {
      (*range)->Release();
      *range = nullptr;
    }
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("ReconversionFunction::CaptureSelection", E_FAIL);
    if (selection) selection->Release();
    if (*range) {
      (*range)->Release();
      *range = nullptr;
    }
    return E_FAIL;
  }
}

}  // namespace azookey::tsf
