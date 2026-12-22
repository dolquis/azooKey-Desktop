#include "azookey/tsf/CandidateListUIElement.h"

#include <OleAuto.h>

#include <algorithm>
#include <new>
#include <utility>

#include "azookey/core/CandidatePage.h"

namespace azookey::tsf {

CandidateListUIElement::CandidateListUIElement(std::vector<std::wstring> items, int selected_idx,
                                               std::wstring notice)
    : items_(std::move(items)),
      notice_(std::move(notice)),
      selected_idx_(ClampSelection(selected_idx, items_.size())) {}

STDMETHODIMP CandidateListUIElement::QueryInterface(REFIID riid, void** ppvObj) {
  if (!ppvObj) return E_POINTER;
  *ppvObj = nullptr;
  if (riid == IID_IUnknown || riid == IID_ITfUIElement || riid == IID_ITfCandidateListUIElement ||
      riid == IID_ITfCandidateListUIElementBehavior) {
    *ppvObj = static_cast<ITfCandidateListUIElementBehavior*>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

STDMETHODIMP_(ULONG) CandidateListUIElement::AddRef() {
  return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
}

STDMETHODIMP_(ULONG) CandidateListUIElement::Release() {
  const auto c = static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  if (c == 0) delete this;
  return c;
}

STDMETHODIMP CandidateListUIElement::GetDescription(BSTR* pbstrDescription) {
  if (!pbstrDescription) return E_INVALIDARG;
  *pbstrDescription = SysAllocString(notice_.empty() ? L"azooKey Candidate List" : notice_.c_str());
  return *pbstrDescription ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP CandidateListUIElement::GetGUID(GUID* pguid) {
  if (!pguid) return E_INVALIDARG;
  *pguid = kCandidateListUiElementGuid;
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::Show(BOOL bShow) {
  shown_ = bShow != FALSE;
  if (show_callback_) show_callback_(shown_);
  if (state_observer_) state_observer_(state_context_);
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::IsShown(BOOL* pbShow) {
  if (!pbShow) return E_INVALIDARG;
  *pbShow = shown_ ? TRUE : FALSE;
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::GetUpdatedFlags(DWORD* pdwFlags) {
  if (!pdwFlags) return E_INVALIDARG;
  *pdwFlags = updated_flags_;
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::GetDocumentMgr(ITfDocumentMgr** ppdim) {
  if (!ppdim) return E_INVALIDARG;
  *ppdim = nullptr;
  return S_FALSE;
}

STDMETHODIMP CandidateListUIElement::GetCount(UINT* puCount) {
  if (!puCount) return E_INVALIDARG;
  *puCount = static_cast<UINT>(items_.size());
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::GetSelection(UINT* puIndex) {
  if (!puIndex) return E_INVALIDARG;
  if (selected_idx_ < 0) return S_FALSE;
  *puIndex = static_cast<UINT>(selected_idx_);
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::GetString(UINT uIndex, BSTR* pstr) {
  if (!pstr) return E_INVALIDARG;
  *pstr = nullptr;
  if (uIndex >= items_.size()) return E_INVALIDARG;
  const std::wstring& item = items_[uIndex];
  if (item.empty()) {
    *pstr = SysAllocString(L"");
    return *pstr ? S_OK : E_OUTOFMEMORY;
  }
  *pstr = SysAllocStringLen(item.data(), static_cast<UINT>(item.size()));
  return *pstr ? S_OK : E_OUTOFMEMORY;
}

// M68: nine candidates to a page, or the split the app set while it draws the
// list (tsf-deep-integration-spec §2.3).
STDMETHODIMP CandidateListUIElement::GetPageIndex(UINT* pIndex, UINT uSize, UINT* puPageCnt) {
  if (!puPageCnt) return E_INVALIDARG;
  const size_t pages = core::CandidatePageCount(items_.size(), AppPageSplit());
  *puPageCnt = static_cast<UINT>(pages);
  // A null buffer asks for the count first (Microsoft Learn, GetPageIndex). A
  // short buffer takes the first pages and still gets S_OK: Learn lists only
  // S_OK, E_FAIL and E_INVALIDARG and leaves that case open.
  if (!pIndex) return S_OK;
  const size_t filled = std::min<size_t>(uSize, pages);
  for (size_t i = 0; i < filled; ++i)
    pIndex[i] =
        static_cast<UINT>(core::CandidatePageNumbered(i, items_.size(), AppPageSplit()).begin);
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::SetPageIndex(UINT* pIndex, UINT uPageCnt) {
  // A usable split has at most one page per candidate; checked before the copy
  // so a wrong count never reads past the app's array.
  if (!pIndex || uPageCnt == 0 || uPageCnt > items_.size()) return E_INVALIDARG;
  try {
    std::vector<uint32_t> starts(pIndex, pIndex + uPageCnt);
    if (!core::IsValidCandidatePageStarts(starts, items_.size())) return E_INVALIDARG;
    // Kept while the TIP draws too; AppPageSplit applies it once the app does.
    app_page_starts_ = std::move(starts);
    if (state_observer_) state_observer_(state_context_);
    return S_OK;
  } catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
  }
}

STDMETHODIMP CandidateListUIElement::GetCurrentPage(UINT* puPage) {
  if (!puPage) return E_INVALIDARG;
  *puPage = static_cast<UINT>(CurrentPage());
  return S_OK;
}

STDMETHODIMP CandidateListUIElement::SetSelection(UINT nIndex) {
  if (nIndex >= items_.size()) return E_INVALIDARG;
  return CallBehaviorHandler(CandidateListBehavior::SetSelection, nIndex);
}

STDMETHODIMP CandidateListUIElement::Finalize() {
  return CallBehaviorHandler(CandidateListBehavior::Finalize, 0);
}

STDMETHODIMP CandidateListUIElement::Abort() {
  return CallBehaviorHandler(CandidateListBehavior::Abort, 0);
}

void CandidateListUIElement::Update(std::vector<std::wstring> items, int selected_idx,
                                    DWORD updated_flags) {
  // The default split depends only on the page count; an app's split only on
  // itself, and it never survives a different list.
  const auto split = [this] {
    return std::pair{core::IsValidCandidatePageStarts(AppPageSplit(), items_.size()),
                     core::CandidatePageCount(items_.size(), AppPageSplit())};
  };
  const auto split_before = split();
  const size_t page = CurrentPage();
  // Showing the same list to the app keeps its split (Show(FALSE), §2.3).
  if (items != items_) app_page_starts_.clear();
  items_ = std::move(items);
  selected_idx_ = ClampSelection(selected_idx, items_.size());
  if (split() != split_before) updated_flags |= TF_CLUIE_PAGEINDEX;
  if (CurrentPage() != page) updated_flags |= TF_CLUIE_CURRENTPAGE;
  updated_flags_ = updated_flags;
}

void CandidateListUIElement::UpdateSelection(int selected_idx, DWORD updated_flags) {
  const size_t page = CurrentPage();
  selected_idx_ = ClampSelection(selected_idx, items_.size());
  // Moving the selection never moves the split, only the current page.
  if (CurrentPage() != page) updated_flags |= TF_CLUIE_CURRENTPAGE;
  updated_flags_ = updated_flags;
}

void CandidateListUIElement::SetShown(bool shown) { shown_ = shown; }

void CandidateListUIElement::SetShowCallback(std::function<void(bool)> callback) {
  show_callback_ = std::move(callback);
}

void CandidateListUIElement::SetBehaviorHandler(CandidateListBehaviorHandler handler,
                                                void* context) {
  behavior_handler_ = handler;
  behavior_context_ = handler ? context : nullptr;
}

HRESULT CandidateListUIElement::CallBehaviorHandler(CandidateListBehavior behavior, UINT index) {
  const CandidateListBehaviorHandler handler = behavior_handler_;
  if (!handler) return E_FAIL;
  // Finalize and Abort end the list, which detaches and releases this element
  // from inside the call; the app's reference may already be its last.
  AddRef();
  const HRESULT hr = handler(behavior, index, behavior_context_);
  Release();
  return hr;
}

const std::vector<uint32_t>& CandidateListUIElement::AppPageSplit() const {
  static const std::vector<uint32_t> kNinePerPage;
  return shown_ ? kNinePerPage : app_page_starts_;
}

size_t CandidateListUIElement::CurrentPage() const {
  if (selected_idx_ < 0) return 0;
  return core::CandidatePageAt(static_cast<size_t>(selected_idx_), items_.size(), AppPageSplit())
      .page;
}

int CandidateListUIElement::ClampSelection(int selected_idx, size_t count) {
  if (count == 0) return -1;
  return std::clamp(selected_idx, 0, static_cast<int>(count) - 1);
}

}  // namespace azookey::tsf
