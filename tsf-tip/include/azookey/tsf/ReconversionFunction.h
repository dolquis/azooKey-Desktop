#pragma once

#include <Windows.h>
#include <ctffunc.h>
#include <msctf.h>
#include <wrl/client.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/tsf/DisplayAttribute.h"

namespace azookey::tsf {

// The provider supplies candidates from the Host. It must impose a bounded
// deadline: TSF calls GetReconversion on the caller's apartment.
using ReconversionCandidateProvider = std::function<HRESULT(
    ITfRange* range, const std::wstring& surface, std::vector<std::wstring>& candidates)>;

// Where the reconverted range lies on screen, read in the same session as the
// list. `valid` is false when the active view gave no extent (a failure, an
// empty rect or TS_E_NOLAYOUT); `rect` is then unset. `window` is the view's
// window for the physical-point conversion, or null.
struct ReconversionTextExtent {
  bool valid{false};
  RECT rect{};
  HWND window{nullptr};
};

// Receives the list RequestReconversion built, or why there is none, with the
// range's extent. `list` is borrowed: the receiver AddRefs it to keep it.
using ReconversionListCallback =
    std::function<void(HRESULT hr, ITfCandidateList* list, const ReconversionTextExtent& extent)>;

// Receives the outcome of a RequestCandidateReplacement session, inside it:
// further reads use `cookie` rather than request a nested lock.
using CandidateReplacementCallback = std::function<void(HRESULT hr, TfEditCookie cookie)>;
// Asked first inside the session: false when the request went stale.
using CandidateReplacementGuard = std::function<bool()>;

// UTF-16 code units of the longest text reconversion takes.
inline constexpr size_t kMaxReconversionUnits = 256;

// Whether `range` is exactly `tip_selection`, the range the TIP last selected by
// itself, or null. Ranges of different contexts do not compare, so they do not
// match either.
bool IsTipSelection(ITfRange* range, ITfRange* tip_selection, TfEditCookie cookie);

// Whether `selection` is a caret at the end of `range`, where an ended mark
// leaves it (proofread-view-spec §2.5). False without a `range`.
bool IsCaretAtEnd(ITfRange* selection, ITfRange* range, TfEditCookie cookie);

// Whether `range` still holds `text`. False when it cannot be read.
bool HoldsText(ITfRange* range, const std::wstring& text, TfEditCookie cookie);

// Whether reconversion takes `text`: some kana or kanji.
bool ContainsJapanese(std::wstring_view text);

// The composition one edit session starts over a range the TIP selected, for a
// later one to replace the text in and end (proofread-view-spec §2.6), or to
// show where the range is until then (§2.5). Chromium applies a lock's edits
// when it ends, and only a composition that stood before the lock is replaced
// in place, so the second session is requested after the first returned, never
// inside it.
class TipRangeComposition {
 public:
  // What stays selected once the composition ended.
  enum class Leave { CaretAtEnd, Range };
  // `stage` names the composition in the log.
  explicit TipRangeComposition(Leave leave, const char* stage = "replace_composition")
      : leave_(leave), stage_(stage) {}

  // Writes no text. Fails when the application starts no composition.
  HRESULT Start(ITfContext* context, ITfRange* range, TfEditCookie cookie);
  // Underlines its text, `length` UTF-16 code units, until the end.
  HRESULT Underline(TfEditCookie cookie, LONG length,
                    const TfGuidAtom (&atoms)[kDisplayAttributeKindCount]);
  bool standing() const { return composition_ != nullptr; }
  // Standing, and not ended by the application meanwhile.
  bool alive() const { return standing() && !*terminated_; }
  // Whether RequestEnd was called for it, also where the application refused.
  bool end_requested() const { return end_requested_; }
  ITfContext* context() const { return context_.Get(); }
  // Runs `write`, if any, on the composition's range and ends the composition
  // whatever comes of it. Returns the outcome of `write`, or E_ABORT without
  // one. Writes nothing once the application ended the composition itself.
  // Where nothing was written, a selection moved off the range since stays.
  HRESULT Finish(TfEditCookie cookie, const std::function<HRESULT(ITfRange*)>& write);
  // Ends `composition` without writing, in a session of its own. `ended`, if
  // any, runs inside it with the outcome of Finish. Returns S_OK when it ended
  // now, TF_S_ASYNC while the session is queued, or the failure.
  static HRESULT RequestEnd(
      std::shared_ptr<TipRangeComposition> composition, TfClientId client_id,
      DWORD flags = TF_ES_ASYNC,
      std::function<void(HRESULT hr, TfEditCookie cookie)> ended = {}) noexcept;

 private:
  bool SelectionStillTips(ITfRange* range, TfEditCookie cookie) const;

  Leave leave_;
  const char* stage_;
  Microsoft::WRL::ComPtr<ITfContext> context_;
  Microsoft::WRL::ComPtr<ITfComposition> composition_;
  Microsoft::WRL::ComPtr<ITfProperty> attribute_;
  std::shared_ptr<bool> terminated_;
  bool end_requested_{false};
};

// Replaces `original` in `range` with `replacement` for the TIP's own candidate
// UI (Enter, digit or click). A click arrives outside any application callback,
// where Word refuses a synchronous lock (DEV-1926), so the session is
// TF_ES_ASYNCDONTCARE. Inside it, a false `still_wanted` leaves the text alone
// and `done` gets E_ABORT; a range that no longer reads `original` gets
// TF_E_NOCONVERSION. `done` runs inside the session. Returns S_OK when the
// session ran now and TF_S_ASYNC while it is queued; on failure `done` never runs.
//
// `tip_selection`, when given, is the range the TIP last selected by itself.
// Chromium does not pass such a selection on to the page and would insert the
// text at the page's caret, so a `range` equal to it is replaced through a
// composition: one session starts it and the next replaces the text and ends it
// (proofread-view-spec §2.6). An application that starts none keeps its text.
// When the first session is queued, it replaces the text by itself.
//
// An `original` longer than `max_units` UTF-16 code units is not replaced.
//
// `mark`, when given, is a composition that already stands over `range`: the
// text is replaced in it, in one session that ends it.
HRESULT RequestCandidateReplacement(ITfRange* range, TfClientId client_id, std::wstring original,
                                    std::wstring replacement,
                                    CandidateReplacementGuard still_wanted,
                                    CandidateReplacementCallback done,
                                    ITfRange* tip_selection = nullptr,
                                    size_t max_units = kMaxReconversionUnits,
                                    std::shared_ptr<TipRangeComposition> mark = {});

class ReconversionFunction final : public ITfFnReconversion {
 public:
  ReconversionFunction(TfClientId client_id, ReconversionCandidateProvider provider);
  ReconversionFunction(const ReconversionFunction&) = delete;
  ReconversionFunction& operator=(const ReconversionFunction&) = delete;

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
  STDMETHODIMP_(ULONG) AddRef() override;
  STDMETHODIMP_(ULONG) Release() override;
  STDMETHODIMP GetDisplayName(BSTR* name) override;
  STDMETHODIMP QueryRange(ITfRange* range, ITfRange** new_range, BOOL* convertible) override;
  STDMETHODIMP GetReconversion(ITfRange* range, ITfCandidateList** candidates) override;
  STDMETHODIMP Reconvert(ITfRange* range) override;

  // Convenience entry point for the conversion key; call outside an EditSession.
  HRESULT ReconvertSelection(ITfContext* context);
  // A caret at the end of `left_range`, if given, stands for that range.
  HRESULT CaptureSelection(ITfContext* context, ITfRange** range, std::wstring& surface,
                           ITfRange* expected_range = nullptr, ITfRange* left_range = nullptr);
  // GetReconversion for callers outside an application callback, where an
  // application may refuse a synchronous lock (Word: TS_E_SYNCHRONOUS). The
  // range is read in a TF_ES_ASYNCDONTCARE session and the provider and `done`
  // run inside it. Returns TF_S_ASYNC while the session is queued; on failure
  // `done` never runs.
  HRESULT RequestReconversion(ITfRange* range, ReconversionListCallback done);

 private:
  ~ReconversionFunction() = default;
  HRESULT BuildCandidateList(ITfRange* range, std::wstring surface, ITfCandidateList** candidates,
                             const char* stage);

  LONG ref_count_{1};
  TfClientId client_id_;
  ReconversionCandidateProvider provider_;
};

}  // namespace azookey::tsf
