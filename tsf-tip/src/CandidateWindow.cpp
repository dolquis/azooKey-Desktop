#include "azookey/tsf/CandidateWindow.h"

#include <ShellScalingApi.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <d3d11.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <string>

#include "CandidateSelection.h"
#include "azookey/core/CandidatePage.h"
#include "azookey/tsf/CaretRectResolver.h"
#include "azookey/tsf/DpiScaling.h"
#include "azookey/tsf/RenderingEngine.h"

namespace azookey::tsf {

using Microsoft::WRL::ComPtr;

// Text formats from the system message font at the window's DPI.
struct CandidateWindow::TextStyle {
  ComPtr<IDWriteFactory> factory;
  ComPtr<IDWriteTextFormat> line;      // One line, left aligned, cut with an ellipsis.
  ComPtr<IDWriteTextFormat> centered;  // Buttons and the lock.
  ComPtr<IDWriteTextFormat> wrapped;   // Banner and details text, from the top.
};

struct CandidateWindow::RenderState {
  RenderingEngine engine;
};

namespace {

constexpr wchar_t kClassName[] = L"azooKeyCandidateWnd";
constexpr wchar_t kDetailsClassName[] = L"azooKeyCandidateHealthDetailsWnd";
constexpr wchar_t kSecureIndicatorText[] = L"🔒";
constexpr wchar_t kSecureToastText[] = L"🔒 セーフ入力中: 学習・AI・予測は停止しています";
// Key hints at the head of the first two prediction rows (native-ui-spec §4.2).
constexpr const wchar_t* kPredictionHints[] = {L"Tab", L"⇧Tab"};

const wchar_t* HealthBannerText(CandidateHealthState state) {
  switch (state) {
    case CandidateHealthState::DegradedSimple:
      return L"⚠️ 変換エンジンに接続できないため、かな・カタカナ候補で継続しています";
    case CandidateHealthState::DegradedModel:
      return L"⚠️ Zenzai を使えないため、簡易変換で継続しています";
    case CandidateHealthState::SafeMode:
      return L"⚠️ 異常終了が続いたため、セーフモードで動作しています（AI と学習を停止中）";
    case CandidateHealthState::Healthy:
      return L"";
  }
  return L"";
}

// What the user does comes first; paths, setting keys and commands close the
// text (native-ui-spec §4.1, wording per sideload-packaging-spec §3.2). The
// steps name the settings app's panes and fields as they are labeled today.
const wchar_t* HealthDetailsText(CandidateHealthState state) {
  switch (state) {
    case CandidateHealthState::DegradedSimple:
      return L"変換エンジンに接続できないため、ひらがなやカタカナなどの簡易な候補で入力を続けて"
             L"います。変換エンジンには自動でつなぎ直し、つながれば元の変換に戻ります。\n\n"
             L"調べるときのコマンド: azookey_diag.exe --json\n"
             L"診断ファイルの作成: azookey_diag.exe --collect --output azookey-diag.zip";
    case CandidateHealthState::DegradedModel:
      return L"Zenzai のモデルを読み込めないため、簡易変換で入力を続けています。設定アプリの"
             L"「AI 変換」で「使うモデル」を確かめてから、「再試行」を押してください。\n\n"
             L"調べるときのコマンド: azookey_diag.exe --json";
    case CandidateHealthState::SafeMode:
      return L"変換エンジンの異常終了が続いたため、セーフモードで動いています（AI と学習は止めて"
             L"います）。直前に変えたモデルや推論デバイスなどの設定を元に戻してから、設定アプリの"
             L"「詳細」で「セーフモードを解除する」を押し、保存してください。\n\n"
             L"設定ファイル: %LOCALAPPDATA%\\azooKey\\config\\settings.json（safeMode.enabled）\n"
             L"調べるときのコマンド: azookey_diag.exe --json";
    case CandidateHealthState::Healthy:
      return L"";
  }
  return L"";
}

#ifdef AZOOKEY_TSF_TESTING
std::wstring g_health_banner_text_for_test;
#endif

// The banner text of a state; tests may stand in a longer one.
std::wstring BannerText(CandidateHealthState state) {
#ifdef AZOOKEY_TSF_TESTING
  if (!g_health_banner_text_for_test.empty()) return g_health_banner_text_for_test;
#endif
  return HealthBannerText(state);
}

HMODULE GetTipModuleHandle() {
  HMODULE module = nullptr;
  if (GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&GetTipModuleHandle), &module)) {
    return module;
  }
  return nullptr;
}

#ifdef AZOOKEY_TSF_TESTING
UINT g_monitor_dpi_for_test = 0;
CandidateWindow::RenderFailureForTest g_render_failure_for_test =
    CandidateWindow::RenderFailureForTest::None;
uint64_t g_exposure_time_for_test = 0;
int g_client_area_animation_for_test = -1;
POINT g_last_monitor_point_for_test{0, 0};
RECT g_work_area_for_test{0, 0, 0, 0};
#endif

// The monitor and work area the candidate window opens on, for both modes
// (legacy-parity-spec §9.2).
MonitorWorkArea ResolveCandidateMonitor(POINT anchor) {
#ifdef AZOOKEY_TSF_TESTING
  g_last_monitor_point_for_test = anchor;
  MonitorWorkArea monitor = ResolveMonitorWorkArea(DefaultMonitorWin32Api(), anchor);
  if (!IsRectEmpty(&g_work_area_for_test)) monitor.work_area = g_work_area_for_test;
  return monitor;
#else
  return ResolveMonitorWorkArea(DefaultMonitorWin32Api(), anchor);
#endif
}

// The window draws nine candidates to a page (legacy-parity-spec §1.4); an
// app's own split applies only while the app draws the list.
core::CandidatePageRange WindowPageAt(int index, int count) {
  return core::CandidatePageAt(static_cast<size_t>(std::max(index, 0)),
                               static_cast<size_t>(std::max(count, 0)));
}

std::wstring RowNumber(int index, int count) {
  return std::to_wstring(CandidateWindow::ComputeRowNumber(index, count)) + L". ";
}

// The candidate window fades in over this long when it appears (native-ui-spec §6.1).
constexpr double kFadeInSeconds = 0.15;

// "Show animations in Windows" off turns the fade into an immediate full opacity
// (native-ui-spec §6.3). Read on each appearance, so a change applies at once.
bool ClientAreaAnimationEnabled() {
#ifdef AZOOKEY_TSF_TESTING
  if (g_client_area_animation_for_test >= 0) return g_client_area_animation_for_test != 0;
#endif
  BOOL enabled = TRUE;
  if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) return true;
  return enabled != FALSE;
}

// A device stack that failed to initialize this many times in a row is not
// retried until the next Create (native-ui-spec §4.1).
constexpr int kMaxRenderInitFailures = 3;

// The GPU was reset or removed; the whole device stack has to be rebuilt.
bool IsDeviceLost(HRESULT hr) {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == D2DERR_RECREATE_TARGET;
}

D2D1_COLOR_F ToColorF(COLORREF color) {
  return D2D1::ColorF(GetRValue(color) / 255.0f, GetGValue(color) / 255.0f,
                      GetBValue(color) / 255.0f, 1.0f);
}

D2D1_RECT_F ToRectF(const RECT& rect) {
  return D2D1::RectF(static_cast<FLOAT>(rect.left), static_cast<FLOAT>(rect.top),
                     static_cast<FLOAT>(rect.right), static_cast<FLOAT>(rect.bottom));
}

HRESULT CreateFormat(IDWriteFactory* factory, UINT dpi, DWRITE_WORD_WRAPPING wrapping,
                     DWRITE_TEXT_ALIGNMENT text_alignment,
                     DWRITE_PARAGRAPH_ALIGNMENT paragraph_alignment, bool ellipsis,
                     ComPtr<IDWriteTextFormat>& format) {
  HRESULT hr = CreateMessageTextFormat(factory, dpi, &format);
  if (FAILED(hr) || FAILED(hr = format->SetWordWrapping(wrapping)) ||
      FAILED(hr = format->SetTextAlignment(text_alignment)) ||
      FAILED(hr = format->SetParagraphAlignment(paragraph_alignment)))
    return hr;
  if (!ellipsis) return S_OK;
  ComPtr<IDWriteInlineObject> sign;
  if (FAILED(hr = factory->CreateEllipsisTrimmingSign(format.Get(), &sign))) return hr;
  const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
  return format->SetTrimming(&trimming, sign.Get());
}

HRESULT CreateHealthBannerLayout(IDWriteFactory* factory, IDWriteTextFormat* format,
                                 const std::wstring& text, FLOAT width, FLOAT height,
                                 IDWriteTextLayout** layout) {
  if (text.empty() || width <= 0.0f || height <= 0.0f) return E_INVALIDARG;
  const auto length = static_cast<UINT32>(text.size());
  const HRESULT hr = factory->CreateTextLayout(text.c_str(), length, format, width, height, layout);
  if (FAILED(hr)) return hr;

  constexpr wchar_t kEmojiPresentationSelector = L'\uFE0F';
  for (UINT32 pos = 1; pos < length; ++pos) {
    if (text[pos] != kEmojiPresentationSelector) continue;
    UINT32 start = pos - 1;
    // DirectWrite takes UTF-16 offsets. Keep both surrogates of the base character.
    if (IS_LOW_SURROGATE(text[start])) {
      if (start == 0 || !IS_HIGH_SURROGATE(text[start - 1])) continue;
      --start;
    } else if (IS_HIGH_SURROGATE(text[start]) || text[start] == kEmojiPresentationSelector) {
      continue;
    }
    (*layout)->SetFontFamilyName(L"Segoe UI Emoji", {start, pos - start + 1});
  }
  return hr;
}

// One drawing pass: fills, a frame, and text with color fonts (native-ui-spec §3.4).
class Painter {
 public:
  Painter(ID2D1DeviceContext* context, IDWriteFactory* factory)
      : context_(context), factory_(factory) {
    context_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &brush_);
  }

  bool ok() const { return brush_ != nullptr; }

  void Fill(const RECT& rect, COLORREF color) {
    brush_->SetColor(ToColorF(color));
    context_->FillRectangle(ToRectF(rect), brush_.Get());
  }

  // A one-pixel border along the inside of the client area.
  void Frame(int width, int height, COLORREF color) {
    brush_->SetColor(ToColorF(color));
    context_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, static_cast<FLOAT>(width) - 0.5f,
                                        static_cast<FLOAT>(height) - 0.5f),
                            brush_.Get());
  }

  // A one-pixel border along the inside of a rect (the banner buttons).
  void Outline(const RECT& rect, COLORREF color) {
    brush_->SetColor(ToColorF(color));
    context_->DrawRectangle(
        D2D1::RectF(static_cast<FLOAT>(rect.left) + 0.5f, static_cast<FLOAT>(rect.top) + 0.5f,
                    static_cast<FLOAT>(rect.right) - 0.5f, static_cast<FLOAT>(rect.bottom) - 0.5f),
        brush_.Get());
  }

  void Text(const std::wstring& text, IDWriteTextFormat* format, const RECT& rect, COLORREF color) {
    if (text.empty() || rect.right <= rect.left || rect.bottom <= rect.top) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format,
                                          static_cast<FLOAT>(rect.right - rect.left),
                                          static_cast<FLOAT>(rect.bottom - rect.top), &layout)))
      return;
    Text(layout.Get(), rect, color);
  }

  void Text(IDWriteTextLayout* layout, const RECT& rect, COLORREF color) {
    brush_->SetColor(ToColorF(color));
    context_->DrawTextLayout(
        D2D1::Point2F(static_cast<FLOAT>(rect.left), static_cast<FLOAT>(rect.top)), layout,
        brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }

 private:
  ID2D1DeviceContext* context_;
  IDWriteFactory* factory_;
  ComPtr<ID2D1SolidColorBrush> brush_;
};

}  // namespace

CandidateWindow::CandidateWindow() = default;

CandidateWindow::~CandidateWindow() { Destroy(); }

// static
int CandidateWindow::ScaleForDpi(int value, UINT dpi) { return tsf::ScaleForDpi(value, dpi); }

// static
CandidateWindow::LayoutMetrics CandidateWindow::ComputeLayoutMetrics(UINT dpi) {
  return {
      std::max(1, ScaleForDpi(kBaseItemHeight, dpi)),
      std::max(1, ScaleForDpi(kBaseHorzPad, dpi)),
      std::max(1, ScaleForDpi(kBaseMaxWidth, dpi)),
      std::max(1, ScaleForDpi(kBaseCaretGap, dpi)),
      std::max(1, ScaleForDpi(kBaseMinTextWidth, dpi)),
      std::max(1, ScaleForDpi(kBaseExtraWidth, dpi)),
  };
}

// static
CandidateWindow::ColumnLayout CandidateWindow::ComputeColumnLayout(int max_surface_width,
                                                                   int max_description_width,
                                                                   UINT dpi) {
  const bool has_description = max_description_width > 0;
  const int surface_width =
      has_description ? std::min(max_surface_width, ScaleForDpi(kBaseMaxSurfaceWidth, dpi)) : 0;
  const int column_gap = has_description ? ScaleForDpi(kBaseColumnGap, dpi) : 0;
  const int content_width =
      (has_description ? surface_width : max_surface_width) + column_gap + max_description_width;
  return {surface_width, column_gap, content_width};
}

// static
RECT CandidateWindow::ComputePlacement(POINT anchor, RECT work_area, int width, int height,
                                       int caret_gap) {
  width = std::max(width, 0);
  height = std::max(height, 0);
  if (work_area.right <= work_area.left || work_area.bottom <= work_area.top) {
    return {anchor.x, anchor.y, anchor.x + width, anchor.y + height};
  }
  width = std::min(width, static_cast<int>(work_area.right - work_area.left));
  int x = std::clamp(static_cast<int>(anchor.x), static_cast<int>(work_area.left),
                     static_cast<int>(work_area.right) - width);
  int y = anchor.y;
  // The anchor is the caret's bottom-left; the gap stands in for the caret height.
  if (y + height > work_area.bottom) y = anchor.y - height - caret_gap;
  y = std::max(y, static_cast<int>(work_area.top));
  return {x, y, x + width, y + height};
}

// static
RECT CandidateWindow::ComputeDetailsPlacement(RECT candidate, RECT work_area, int width,
                                              int height) {
  width = std::clamp(width, 0, static_cast<int>(std::max(0L, work_area.right - work_area.left)));
  height = std::clamp(height, 0, static_cast<int>(std::max(0L, work_area.bottom - work_area.top)));
  const int x = std::clamp(
      static_cast<int>(candidate.left), static_cast<int>(work_area.left),
      std::max(static_cast<int>(work_area.left), static_cast<int>(work_area.right) - width));
  int y = static_cast<int>(candidate.bottom);
  if (y + height > work_area.bottom) y = static_cast<int>(candidate.top) - height;
  y = std::clamp(
      y, static_cast<int>(work_area.top),
      std::max(static_cast<int>(work_area.top), static_cast<int>(work_area.bottom) - height));
  return {x, y, x + width, y + height};
}

// static
CandidateWindow::Hit CandidateWindow::HitTest(const HitLayout& layout, POINT point) {
  constexpr Hit kNone{HitTarget::None, -1};
  if (layout.prediction_mode) {
    // Only the rows take clicks: no lock, notice, toast or banner (native-ui-spec §4.2).
    if (layout.item_height <= 0 || point.y < 0 || point.x < 0 || point.x >= layout.client_width)
      return kNone;
    const int row = point.y / layout.item_height;
    if (row < layout.item_count) return {HitTarget::Prediction, row};
    return kNone;
  }
  if (layout.health_banner_visible && point.y >= layout.health_banner_top) {
    if (PtInRect(&layout.details_button, point)) return {HitTarget::HealthDetailsButton, -1};
    if (layout.has_retry_button && PtInRect(&layout.retry_button, point))
      return {HitTarget::HealthRetryButton, -1};
    return {HitTarget::HealthBanner, -1};
  }
  // The lock is not a candidate.
  if (layout.secure_indicator_width > 0 && point.y < layout.item_height &&
      point.x >= layout.client_width - layout.secure_indicator_width)
    return {HitTarget::SecureIndicator, -1};
  if (layout.item_height <= 0) return kNone;
  if (point.y < 0) return kNone;
  // Rows count from the drawn range; the index is the candidate's in the full list.
  const int row = point.y / layout.item_height;
  if (row < layout.item_count) return {HitTarget::Candidate, layout.first_index + row};
  return kNone;
}

// static
int CandidateWindow::ComputeVisibleRows(int count, int item_height, int other_height,
                                        int work_height, bool position_row) {
  if (count <= 0) return 0;
  // Without a usable work area or row height there is nothing to fit into.
  if (item_height <= 0 || work_height <= 0) return count;
  const long long all =
      static_cast<long long>(count) * item_height + other_height + (position_row ? item_height : 0);
  if (all <= work_height) return count;
  // One row is left for the position ("3/12").
  const int rows = (work_height - other_height - item_height) / item_height;
  return std::clamp(rows, 1, count);
}

// static
int CandidateWindow::ComputeFitHeight(POINT anchor, RECT work_area, int flip_gap) {
  const int work_height = static_cast<int>(work_area.bottom - work_area.top);
  if (work_area.right <= work_area.left || work_height <= 0) return 0;
  // The same sides ComputePlacement chooses between: below the anchor, or with
  // the bottom flip_gap above it.
  const long long below = static_cast<long long>(work_area.bottom) - anchor.y;
  const long long above = static_cast<long long>(anchor.y) - flip_gap - work_area.top;
  // At least 1, so a caret with no room on either side still gets the fewest rows.
  return static_cast<int>(std::clamp<long long>(std::max(below, above), 1, work_height));
}

// static
int CandidateWindow::ComputeFirstVisibleRow(int previous_first, int selected, int count,
                                            int visible_rows) {
  if (count <= 0 || visible_rows <= 0 || visible_rows >= count) return 0;
  selected = std::clamp(selected, 0, count - 1);
  int first = previous_first;
  if (selected < first) first = selected;
  if (selected >= first + visible_rows) first = selected - visible_rows + 1;
  return std::clamp(first, 0, count - visible_rows);
}

// static
int CandidateWindow::ComputeRowNumber(int index, int count) {
  return static_cast<int>(static_cast<size_t>(std::max(index, 0)) -
                          WindowPageAt(index, count).begin + 1);
}

// static
int CandidateWindow::ComputeFirstVisibleRowOnPage(int previous_first, int selected, int count,
                                                  int visible_rows) {
  if (count <= 0) return 0;
  selected = std::clamp(selected, 0, count - 1);
  const core::CandidatePageRange page = WindowPageAt(selected, count);
  const int begin = static_cast<int>(page.begin);
  const int end = static_cast<int>(page.end);
  if (visible_rows <= 0 || visible_rows >= end - begin) return begin;
  // Moved only as far as it takes to include the selection, then kept on its
  // page: a page change to the page's first or last candidate draws that end.
  int first = previous_first;
  if (selected < first) first = selected;
  if (selected >= first + visible_rows) first = selected - visible_rows + 1;
  return std::clamp(first, begin, end - visible_rows);
}

// static
UINT CandidateWindow::DpiForMonitor(HMONITOR monitor, HWND fallback_hwnd) {
#ifdef AZOOKEY_TSF_TESTING
  if (g_monitor_dpi_for_test) return g_monitor_dpi_for_test;
#endif
  UINT dpi_x = 0;
  UINT dpi_y = 0;
  if (monitor && SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y)) &&
      dpi_x != 0) {
    return dpi_x;
  }
  if (fallback_hwnd) {
    UINT window_dpi = GetDpiForWindow(fallback_hwnd);
    if (window_dpi != 0) return window_dpi;
  }
  return kDefaultDpi;
}

#ifdef AZOOKEY_TSF_TESTING
namespace testing {

HRESULT CreateHealthBannerLayoutForTest(IDWriteFactory* factory, IDWriteTextFormat* format,
                                        const std::wstring& text, IDWriteTextLayout** layout) {
  return CreateHealthBannerLayout(factory, format, text, 400.0f, 100.0f, layout);
}

}  // namespace testing

// static
CandidateWindow::LayoutMetricsForTest CandidateWindow::ComputeLayoutMetricsForTest(UINT dpi) {
  const LayoutMetrics metrics = ComputeLayoutMetrics(dpi);
  return {metrics.item_height, metrics.horizontal_padding, metrics.max_width,
          metrics.caret_gap,   metrics.min_text_width,     metrics.extra_width};
}

// static
CandidateWindow::ColumnLayoutForTest CandidateWindow::ComputeColumnLayoutForTest(
    int max_surface_width, int max_description_width, UINT dpi) {
  const ColumnLayout layout = ComputeColumnLayout(max_surface_width, max_description_width, dpi);
  return {layout.surface_width, layout.column_gap, layout.content_width};
}

CandidateWindow::Hit CandidateWindow::HitTestForTest(POINT point) const {
  RECT client_rc{};
  if (hwnd_) GetClientRect(hwnd_, &client_rc);
  return HitTest(CurrentHitLayout(client_rc.right), point);
}

// static
void CandidateWindow::SetMonitorDpiForTest(UINT dpi) { g_monitor_dpi_for_test = dpi; }

// static
void CandidateWindow::SetHealthBannerTextForTest(const std::wstring& text) {
  g_health_banner_text_for_test = text;
}

// static
POINT CandidateWindow::LastMonitorPointForTest() { return g_last_monitor_point_for_test; }

void CandidateWindow::SetWorkAreaForTest(RECT work_area) { g_work_area_for_test = work_area; }

// static
void CandidateWindow::SetClientAreaAnimationForTest(int enabled) {
  g_client_area_animation_for_test = enabled;
}

// static
void CandidateWindow::SetRenderFailureForTest(RenderFailureForTest failure) {
  g_render_failure_for_test = failure;
}

void CandidateWindow::SetExposureTimeForTest(uint64_t shown_at_ms) {
  g_exposure_time_for_test = shown_at_ms;
}

bool CandidateWindow::RenderForTest() {
  RECT client_rc{};
  return hwnd_ && GetClientRect(hwnd_, &client_rc) && Render(client_rc.right, client_rc.bottom);
}
#endif

// static
std::unique_ptr<CandidateWindow::TextStyle> CandidateWindow::CreateTextStyle(UINT dpi) noexcept {
  try {
    auto style = std::make_unique<TextStyle>();
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(style->factory.GetAddressOf()))))
      return nullptr;
    IDWriteFactory* factory = style->factory.Get();
    if (FAILED(CreateFormat(factory, dpi, DWRITE_WORD_WRAPPING_NO_WRAP,
                            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true,
                            style->line)) ||
        FAILED(CreateFormat(factory, dpi, DWRITE_WORD_WRAPPING_NO_WRAP,
                            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                            style->centered)) ||
        FAILED(CreateFormat(factory, dpi, DWRITE_WORD_WRAPPING_WRAP, DWRITE_TEXT_ALIGNMENT_LEADING,
                            DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, style->wrapped)))
      return nullptr;
    return style;
  } catch (...) {
    return nullptr;
  }
}

void CandidateWindow::UpdateTheme() {
  const ThemeMode mode = CurrentThemeMode();
  theme_ = ResolveThemeColors(mode);
  ApplyWindowFrameTheme(hwnd_, mode);
}

void CandidateWindow::UpdateDpi(UINT dpi) {
  dpi = NormalizeDpi(dpi);
  if (dpi == dpi_ && text_style_) return;

  auto next = CreateTextStyle(dpi);
  // Keep the metrics and the text at one DPI: a failed style keeps the old pair.
  if (!next && text_style_) return;
  metrics_ = ComputeLayoutMetrics(dpi);
  text_style_ = std::move(next);
  dpi_ = dpi;
}

// static
ATOM CandidateWindow::RegisterWindowClass() {
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetTipModuleHandle();
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = kClassName;
  ATOM a = RegisterClassExW(&wc);
  if (!a && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
    // CreateWindowExW uses the class name, so a non-zero sentinel is enough to
    // distinguish "already registered" from real registration failure.
    a = 1;
  }
  return a;
}

bool CandidateWindow::Create() {
  static ATOM s_atom = RegisterWindowClass();
  if (!s_atom) return false;

  {
    const ScopedPerMonitorDpiAwareness dpi_context;
    // DirectComposition draws the whole window, the border included (native-ui-spec §4.1).
    hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, kClassName,
        nullptr, WS_POPUP, 0, 0, 200, metrics_.item_height, nullptr, nullptr, GetTipModuleHandle(),
        this);
  }
  if (hwnd_) {
    UpdateDpi(GetDpiForWindow(hwnd_));
    UpdateTheme();
  }
  render_init_failures_ = 0;
  render_failed_ = false;
  return hwnd_ != nullptr;
}

void CandidateWindow::Destroy() {
  HideDetails();
  if (hwnd_) {
    KillTimer(hwnd_, kHealthBannerTimer);
    KillTimer(hwnd_, kSecureToastTimer);
    DestroyWindow(hwnd_);
    // hwnd_ is cleared in WM_DESTROY handler.
  }
  render_.reset();
}

int CandidateWindow::MeasureText(const std::wstring& text) const {
  if (!text_style_ || text.empty()) return 0;
  ComPtr<IDWriteTextLayout> layout;
  DWRITE_TEXT_METRICS measured{};
  if (FAILED(text_style_->factory->CreateTextLayout(
          text.c_str(), static_cast<UINT32>(text.size()), text_style_->line.Get(), 100000.0f,
          static_cast<FLOAT>(metrics_.item_height), &layout)) ||
      FAILED(layout->GetMetrics(&measured)))
    return 0;
  return static_cast<int>(std::ceil(measured.widthIncludingTrailingWhitespace));
}

int CandidateWindow::MeasureWrappedLines(const std::wstring& text, int width) const {
  if (!text_style_) return 1;
  ComPtr<IDWriteTextLayout> layout;
  DWRITE_TEXT_METRICS measured{};
  if (FAILED(CreateHealthBannerLayout(text_style_->factory.Get(), text_style_->wrapped.Get(), text,
                                      static_cast<FLOAT>(width), 100000.0f, &layout)) ||
      FAILED(layout->GetMetrics(&measured)))
    return 1;
  return std::max(1, static_cast<int>(measured.lineCount));
}

int CandidateWindow::MeasureWrappedHeight(const std::wstring& text, int width) const {
  if (!text_style_ || text.empty() || width <= 0) return 0;
  ComPtr<IDWriteTextLayout> layout;
  DWRITE_TEXT_METRICS measured{};
  if (FAILED(text_style_->factory->CreateTextLayout(
          text.c_str(), static_cast<UINT32>(text.size()), text_style_->wrapped.Get(),
          static_cast<FLOAT>(width), 100000.0f, &layout)) ||
      FAILED(layout->GetMetrics(&measured)))
    return 0;
  return static_cast<int>(std::ceil(measured.height));
}

int CandidateWindow::HealthBannerTextBottom(int width) const {
  const int top = HealthBannerTop() + ScaleForDpi(3, dpi_);
  const int rows_bottom = HealthBannerTop() + metrics_.item_height * health_banner_lines_;
  if (!text_style_) return rows_bottom;
  const std::wstring text = BannerText(health_state_);
  ComPtr<IDWriteTextLayout> layout;
  if (FAILED(CreateHealthBannerLayout(
          text_style_->factory.Get(), text_style_->wrapped.Get(), text,
          static_cast<FLOAT>(std::max(1, width - metrics_.horizontal_padding * 2)), 100000.0f,
          &layout)))
    return rows_bottom;
  // A short buffer fills nothing and only reports the count, so ask for every line.
  UINT32 count = 0;
  HRESULT hr = layout->GetLineMetrics(nullptr, 0, &count);
  if (hr != E_NOT_SUFFICIENT_BUFFER || count == 0) return rows_bottom;
  std::vector<DWRITE_LINE_METRICS> lines(count);
  if (FAILED(hr = layout->GetLineMetrics(lines.data(), count, &count))) return rows_bottom;
  float height = 0.0f;
  for (UINT32 i = 0; i < std::min<UINT32>(count, kMaxBannerLines); ++i) height += lines[i].height;
  return std::min(rows_bottom, top + static_cast<int>(std::ceil(height)));
}

// static
int CandidateWindow::ComputeDetailsWidth(int candidate_width, UINT dpi) {
  return std::clamp(candidate_width, ScaleForDpi(kBaseDetailsMinWidth, dpi),
                    ScaleForDpi(kBaseDetailsMaxWidth, dpi));
}

// static
int CandidateWindow::ComputeHealthBannerHeight(int text_lines, int item_height) {
  return item_height * (std::clamp(text_lines, 1, kMaxBannerLines) + 1);
}

void CandidateWindow::Show(RECT anchor, const std::vector<CandidateViewItem>& items,
                           int selected_idx, std::wstring notice) {
  if (!hwnd_ || items.empty()) return;
  last_anchor_ = anchor;
  // Both modes open at the anchor's bottom-left and pick the monitor there
  // (legacy-parity-spec §9.2).
  const POINT pt{anchor.left, anchor.bottom};

  const ScopedPerMonitorDpiAwareness dpi_context;
  // The window draws one mode at a time (native-ui-spec §4.1).
  mode_ = Mode::Candidate;
  predictions_.clear();
  if (native_candidate_exposure_ && &items != &items_) {
    const int first = native_candidate_exposure_->first_row;
    const int end = first + native_candidate_exposure_->row_count;
    if (static_cast<std::size_t>(end) > items.size() ||
        !std::equal(items_.begin() + first, items_.begin() + end, items.begin() + first,
                    [](const CandidateViewItem& left, const CandidateViewItem& right) {
                      const bool same_response = left.exposure_id == right.exposure_id ||
                                                 (left.exposure_id && right.exposure_id &&
                                                  *left.exposure_id == *right.exposure_id);
                      return same_response && left.response_index == right.response_index &&
                             left.surface == right.surface && left.description == right.description;
                    })) {
      InvalidateNativeCandidateExposure();
    }
  }
  items_ = items;
  notice_ = std::move(notice);
  selected_idx_ = std::clamp(selected_idx, 0, static_cast<int>(items_.size()) - 1);
  const MonitorWorkArea monitor = ResolveCandidateMonitor(pt);
  UpdateDpi(DpiForMonitor(monitor.monitor, hwnd_));

  // DirectWrite measures the same strings GDI did; widths may differ by a few
  // pixels, while the rows, padding and columns keep their metrics.
  const int count = static_cast<int>(items_.size());
  int max_surface_w = metrics_.min_text_width;
  int max_description_w = 0;
  // Every candidate with the number on its page, so a page change keeps the width.
  for (int i = 0; i < count; ++i) {
    const auto& item = items_[static_cast<size_t>(i)];
    max_surface_w = std::max(max_surface_w, MeasureText(RowNumber(i, count) + item.surface));
    max_description_w = std::max(max_description_w, MeasureText(item.description));
  }
  int notice_width = MeasureText(notice_);
  if (secure_toast_visible_) notice_width = std::max(notice_width, MeasureText(kSecureToastText));

  const ColumnLayout columns = ComputeColumnLayout(max_surface_w, max_description_w, dpi_);
  surface_column_width_ = columns.surface_width;
  int width = std::min(columns.content_width + metrics_.horizontal_padding * 2 +
                           metrics_.extra_width + SecureIndicatorWidth(),
                       metrics_.max_width);
  width =
      std::min(std::max(width, notice_width + metrics_.horizontal_padding * 2), metrics_.max_width);
  // The banner wraps at the window's width and does not widen it, except to fit
  // its two buttons (native-ui-spec §4.1).
  const auto measure_banner = [&] {
    if (!health_banner_visible_) return;
    width = std::max(width, ScaleForDpi(kBaseBannerMinWidth, dpi_));
    health_banner_lines_ = std::min(
        kMaxBannerLines,
        MeasureWrappedLines(BannerText(health_state_), width - metrics_.horizontal_padding * 2));
  };
  measure_banner();
  // Keep the window inside the larger room below or above the caret, so a flip
  // never moves it up over the composition: one page's rows at most, as many as
  // fit, following the selection within the page (native-ui-spec §4.1). The rows
  // do not depend on the page, so a page change keeps the window's size.
  const int page_rows = std::min(count, static_cast<int>(core::kCandidatePageSize));
  // Flipped up, the window's bottom meets the anchor's top, as in prediction mode
  // (native-ui-spec §4.1, §4.2); a point has no height, and caret_gap stands in.
  const int flip_gap = anchor.bottom > anchor.top ? static_cast<int>(anchor.bottom - anchor.top)
                                                  : metrics_.caret_gap;
  const int fit_height = ComputeFitHeight(pt, monitor.work_area, flip_gap);
  const auto fit_rows = [&] {
    const int other_height = (notice_.empty() ? 0 : metrics_.item_height) +
                             (secure_toast_visible_ ? metrics_.item_height : 0) +
                             (health_banner_visible_ ? HealthBannerHeight() : 0);
    visible_rows_ = ComputeVisibleRows(page_rows, metrics_.item_height, other_height, fit_height,
                                       /*position_row=*/count > page_rows);
    first_visible_ =
        ComputeFirstVisibleRowOnPage(first_visible_, selected_idx_, count, visible_rows_);
  };
  fit_rows();
  if (HasPositionRow()) {
    // The widest position, so the width stays put while the selection moves.
    const std::wstring widest = std::to_wstring(count) + L"/" + std::to_wstring(count);
    const int position_width =
        std::min(MeasureText(widest) + metrics_.horizontal_padding * 2, metrics_.max_width);
    if (position_width > width) {
      // A wider window may wrap the banner into fewer lines and fit more rows.
      width = position_width;
      measure_banner();
      fit_rows();
    }
  }
  int height = HealthBannerTop();
  if (health_banner_visible_) height += HealthBannerHeight();
  PresentAt(pt, monitor.work_area, width, height, flip_gap);
}

void CandidateWindow::ShowPredictions(RECT anchor, const std::vector<std::wstring>& predictions) {
  if (!hwnd_) return;
  if (predictions.empty()) {
    if (mode_ == Mode::Prediction) Hide();
    return;
  }
  last_prediction_anchor_ = anchor;

  const ScopedPerMonitorDpiAwareness dpi_context;
  // The candidate details belong to the candidate rows that this mode replaces.
  HideDetails();
  // The window draws one mode at a time (native-ui-spec §4.1); the candidate
  // rows are dropped so no key or click can reach them while predictions show.
  mode_ = Mode::Prediction;
  InvalidateNativeCandidateExposure();
  items_.clear();
  selected_idx_ = 0;
  first_visible_ = 0;
  visible_rows_ = 0;
  predictions_.assign(
      predictions.begin(),
      predictions.begin() + std::min<std::ptrdiff_t>(
                                static_cast<std::ptrdiff_t>(predictions.size()), kMaxPredictions));
  // Both modes pick the monitor at the same anchor point, the extent's bottom-left
  // (legacy-parity-spec §9.2), so switching modes never moves the window across monitors.
  const MonitorWorkArea monitor = ResolveCandidateMonitor({anchor.left, anchor.bottom});
  UpdateDpi(DpiForMonitor(monitor.monitor, hwnd_));

  // Each row: padding, the key hint column, a gap, the prediction, padding.
  hint_column_width_ = std::max(MeasureText(kPredictionHints[0]), MeasureText(kPredictionHints[1]));
  int max_text_w = metrics_.min_text_width;
  for (const auto& prediction : predictions_)
    max_text_w = std::max(max_text_w, MeasureText(prediction));
  const int width =
      std::min(metrics_.horizontal_padding * 2 + hint_column_width_ +
                   ScaleForDpi(kBaseColumnGap, dpi_) + max_text_w + metrics_.extra_width,
               metrics_.max_width);
  // No margin above or below the rows (native-ui-spec §4.2).
  const int height = metrics_.item_height * static_cast<int>(predictions_.size());
  // Below the anchor's bottom-left, or with the bottom at anchor.top when that
  // overflows (legacy-parity-spec §3.2): the anchor's height is the gap to flip over.
  PresentAt({anchor.left, anchor.bottom}, monitor.work_area, width, height,
            static_cast<int>(std::max(0L, anchor.bottom - anchor.top)));
}

void CandidateWindow::PresentAt(POINT pt, RECT work_area, int width, int height, int flip_gap) {
  const RECT placement = ComputePlacement(pt, work_area, width, height, flip_gap);
  const int placed_width = placement.right - placement.left;
  const int placed_height = placement.bottom - placement.top;
  const bool appearing = !IsWindowVisible(hwnd_);
  if (appearing) InvalidateNativeCandidateExposure();
  showing_ = true;
  // Without a committed frame the window would be invisible yet still take
  // clicks, so it stays hidden until a later Show or state change draws one.
  if (Render(placed_width, placed_height)) {
    render_failed_ = false;
    if (appearing) StartAppearance();
    // Marked before it shows, so an observer never sees it visible without a mode.
    UpdateModeProperty(true);
    if (SetWindowPos(hwnd_, HWND_TOPMOST, placement.left, placement.top, placed_width,
                     placed_height, SWP_SHOWWINDOW | SWP_NOACTIVATE)) {
      RecordNativeCandidateExposure();
    } else {
      InvalidateNativeCandidateExposure();
    }
  } else {
    render_failed_ = true;
    InvalidateNativeCandidateExposure();
    HideDetails();
    ShowWindow(hwnd_, SW_HIDE);
    UpdateModeProperty(false);
  }
  showing_ = false;
  if (on_render_result_) on_render_result_(!render_failed_, on_render_result_context_);
}

void CandidateWindow::Hide() {
  InvalidateNativeCandidateExposure();
  HideDetails();
  render_failed_ = false;
  if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
  UpdateModeProperty(false);
  HideHealthBanner();
  HideSecureToast();
}

void CandidateWindow::UpdateModeProperty(bool on_screen) {
  if (!hwnd_) return;
  if (!on_screen) {
    RemovePropW(hwnd_, kModeProperty);
    return;
  }
  const UINT_PTR value =
      mode_ == Mode::Prediction ? kModePropertyPrediction : kModePropertyCandidate;
  SetPropW(hwnd_, kModeProperty, reinterpret_cast<HANDLE>(value));
}

void CandidateWindow::SetSecureIndicator(bool visible) {
  if (secure_indicator_visible_ == visible) return;
  secure_indicator_visible_ = visible;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
}

void CandidateWindow::ShowSecureToast() {
  if (!hwnd_) return;
  secure_toast_visible_ = true;
  secure_toast_until_ = GetTickCount64() + kSecureToastDurationMs;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
  SetTimer(hwnd_, kSecureToastTimer, kSecureToastDurationMs, nullptr);
}

void CandidateWindow::ResumeSecureToast() {
  if (!hwnd_ || secure_toast_visible_) return;
  const ULONGLONG now = GetTickCount64();
  if (now >= secure_toast_until_) return;
  secure_toast_visible_ = true;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
  SetTimer(hwnd_, kSecureToastTimer, static_cast<UINT>(secure_toast_until_ - now), nullptr);
}

void CandidateWindow::HideSecureToast() {
  if (hwnd_) KillTimer(hwnd_, kSecureToastTimer);
  if (!secure_toast_visible_) return;
  secure_toast_visible_ = false;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
}

void CandidateWindow::ShowHealthBanner(CandidateHealthState state) {
  if (state == CandidateHealthState::Healthy) {
    HideDetails();
    // Hiding the banner redraws synchronously and may show a pending replacement.
    // Settle the old state before that callback so it cannot overwrite the new one.
    health_state_ = state;
    health_banner_until_ = 0;
    HideHealthBanner();
    return;
  }
  if (!hwnd_) return;
  if (state != health_state_) HideDetails();
  health_state_ = state;
  health_banner_visible_ = true;
  health_banner_until_ = GetTickCount64() + kHealthBannerDurationMs;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
  SetTimer(hwnd_, kHealthBannerTimer, kHealthBannerDurationMs, nullptr);
}

void CandidateWindow::ResumeHealthBanner() {
  if (!hwnd_ || health_banner_visible_ || health_state_ == CandidateHealthState::Healthy) return;
  const ULONGLONG now = GetTickCount64();
  if (now >= health_banner_until_) return;
  health_banner_visible_ = true;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
  SetTimer(hwnd_, kHealthBannerTimer, static_cast<UINT>(health_banner_until_ - now), nullptr);
}

void CandidateWindow::HideHealthBanner() {
  if (hwnd_) KillTimer(hwnd_, kHealthBannerTimer);
  if (!health_banner_visible_) return;
  health_banner_visible_ = false;
  if (IsVisible() || render_failed_) ResizeAtLastAnchor();
}

void CandidateWindow::SetRetryInFlight(bool in_flight) {
  retry_in_flight_ = in_flight;
  Repaint();
}

bool CandidateWindow::ShowDetails() {
  if (!IsVisible() || health_state_ == CandidateHealthState::Healthy) return false;
  HideDetails();
  static const ATOM details_class = []() -> ATOM {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
    wc.lpfnWndProc = DetailsWndProc;
    wc.hInstance = GetTipModuleHandle();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kDetailsClassName;
    ATOM atom = RegisterClassExW(&wc);
    if (atom) return atom;
    return GetLastError() == ERROR_CLASS_ALREADY_EXISTS ? ATOM{1} : ATOM{0};
  }();
  if (!details_class) return false;

  RECT candidate_rc{};
  GetWindowRect(hwnd_, &candidate_rc);
  const MonitorWorkArea monitor = ResolveMonitorWorkArea(
      DefaultMonitorWin32Api(), {candidate_rc.left + (candidate_rc.right - candidate_rc.left) / 2,
                                 candidate_rc.top + (candidate_rc.bottom - candidate_rc.top) / 2});
  if (monitor.work_area.right <= monitor.work_area.left) return false;
  // The candidate window's width within 320..480 at 96 DPI, and the measured
  // text's height plus the close row; ComputeDetailsPlacement keeps it in the work area.
  const int width = ComputeDetailsWidth(candidate_rc.right - candidate_rc.left, dpi_);
  const int height = MeasureWrappedHeight(HealthDetailsText(health_state_),
                                          width - metrics_.horizontal_padding * 2) +
                     metrics_.horizontal_padding * 2 + metrics_.item_height;
  const RECT placement = ComputeDetailsPlacement(candidate_rc, monitor.work_area, width, height);
  details_hwnd_ = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
      kDetailsClassName, nullptr, WS_POPUP, placement.left, placement.top,
      placement.right - placement.left, placement.bottom - placement.top, hwnd_, nullptr,
      GetTipModuleHandle(), this);
  if (!details_hwnd_ || !RenderDetails()) return false;
  ShowWindow(details_hwnd_, SW_SHOWNOACTIVATE);
  return true;
}

void CandidateWindow::HideDetails() {
  if (details_hwnd_) DestroyWindow(details_hwnd_);
  details_render_.reset();
}

bool CandidateWindow::RenderDetails() {
  RECT client_rc{};
  if (!details_hwnd_) return false;
  if (!GetClientRect(details_hwnd_, &client_rc)) {
    HideDetails();
    return false;
  }
  // The failure record belongs to the candidate window; the popup does not overwrite it.
  const char* const stage = failure_stage_;
  const HRESULT hr = failure_hr_;
  int init_failures = 0;  // The popup retries each time it opens.
  const bool drawn = RenderTo(details_render_, init_failures, details_hwnd_, client_rc.right,
                              client_rc.bottom, &CandidateWindow::DrawDetails);
  failure_stage_ = stage;
  failure_hr_ = hr;
  // An undrawn popup would be invisible yet close on a click; drop it instead.
  if (!drawn) HideDetails();
  return drawn;
}

void CandidateWindow::DrawDetails(ID2D1DeviceContext* context, int width, int height) const {
  // Clear first so a failed brush still commits a defined frame.
  context->Clear(ToColorF(theme_.info_background));
  Painter paint(context, text_style_->factory.Get());
  if (!paint.ok()) return;
  RECT text_rc{0, 0, width, height};
  InflateRect(&text_rc, -metrics_.horizontal_padding, -metrics_.horizontal_padding);
  text_rc.bottom -= metrics_.item_height;
  paint.Text(HealthDetailsText(health_state_), text_style_->wrapped.Get(), text_rc,
             theme_.info_text);
  const RECT close_rc{width - ScaleForDpi(90, dpi_), height - metrics_.item_height, width, height};
  paint.Text(L"[閉じる]", text_style_->centered.Get(), close_rc, theme_.info_text);
  paint.Frame(width, height, theme_.border);
}

// static
LRESULT CALLBACK CandidateWindow::DetailsWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                                 LPARAM lParam) {
  CandidateWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
    self = static_cast<CandidateWindow*>(create->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  } else {
    self = reinterpret_cast<CandidateWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_PAINT: {
      // DirectComposition keeps the last frame; RenderDetails draws on change.
      PAINTSTRUCT paint{};
      BeginPaint(hwnd, &paint);
      EndPaint(hwnd, &paint);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_LBUTTONDOWN:
      if (self) {
        // The popup closes on the press, so the candidate window, which outlives
        // it, takes the release instead of the application below.
        if (self->hwnd_) SetCapture(self->hwnd_);
        self->HideDetails();
      }
      return 0;
    case WM_DESTROY:
      if (self) {
        self->details_hwnd_ = nullptr;
        self->details_render_.reset();
      }
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

void CandidateWindow::ResizeAtLastAnchor() {
  if (mode_ == Mode::Prediction) {
    // Copy first: ShowPredictions assigns the member from its argument.
    if (!predictions_.empty())
      ShowPredictions(last_prediction_anchor_, std::vector<std::wstring>(predictions_));
    return;
  }
  if (!items_.empty()) Show(last_anchor_, items_, selected_idx_, notice_);
}

int CandidateWindow::HealthBannerHeight() const {
  return ComputeHealthBannerHeight(health_banner_lines_, metrics_.item_height);
}

int CandidateWindow::FooterTop() const {
  // Prediction mode has nothing below its rows (native-ui-spec §4.2).
  if (mode_ == Mode::Prediction)
    return metrics_.item_height * static_cast<int>(predictions_.size());
  return metrics_.item_height *
         (visible_rows_ + (HasPositionRow() ? 1 : 0) + (notice_.empty() ? 0 : 1));
}

bool CandidateWindow::HasPositionRow() const {
  // More than one page, or fewer rows than the page holds (native-ui-spec §4.1).
  const int count = static_cast<int>(items_.size());
  return mode_ == Mode::Candidate &&
         (count > static_cast<int>(core::kCandidatePageSize) || visible_rows_ < count);
}

int CandidateWindow::DrawnRowCount() const {
  if (mode_ != Mode::Candidate || items_.empty()) return 0;
  const int count = static_cast<int>(items_.size());
  const int page_end = static_cast<int>(WindowPageAt(first_visible_, count).end);
  // The last page's empty rows are neither drawn nor clicked.
  return std::clamp(page_end - first_visible_, 0, visible_rows_);
}

std::wstring CandidateWindow::PositionText() const {
  return std::to_wstring(selected_idx_ + 1) + L"/" + std::to_wstring(items_.size());
}

int CandidateWindow::HealthBannerTop() const {
  if (mode_ == Mode::Prediction) return FooterTop();
  return FooterTop() + (secure_toast_visible_ ? metrics_.item_height : 0);
}

int CandidateWindow::SecureIndicatorWidth() const {
  return secure_indicator_visible_ && mode_ == Mode::Candidate
             ? ScaleForDpi(kBaseSecureIndicatorWidth, dpi_)
             : 0;
}

// The buttons sit on the banner's last row, right aligned, inset from the row's
// top and bottom so their frames stand apart from the rows around them.
RECT CandidateWindow::HealthDetailsButtonRect(int width) const {
  const int top = HealthBannerTop() + metrics_.item_height * health_banner_lines_;
  const int inset = ScaleForDpi(2, dpi_);
  const int right = health_state_ == CandidateHealthState::DegradedModel
                        ? static_cast<int>(HealthRetryButtonRect(width).left) -
                              ScaleForDpi(kBaseBannerButtonGap, dpi_)
                        : width - metrics_.horizontal_padding;
  return {right - ScaleForDpi(kBaseBannerButtonWidth, dpi_), top + inset, right,
          top + metrics_.item_height - inset};
}

RECT CandidateWindow::HealthRetryButtonRect(int width) const {
  const int top = HealthBannerTop() + metrics_.item_height * health_banner_lines_;
  const int inset = ScaleForDpi(2, dpi_);
  const int right = width - metrics_.horizontal_padding;
  return {right - ScaleForDpi(kBaseBannerButtonWidth, dpi_), top + inset, right,
          top + metrics_.item_height - inset};
}

CandidateWindow::HitLayout CandidateWindow::CurrentHitLayout(int client_width) const {
  const bool prediction = mode_ == Mode::Prediction;
  return {metrics_.item_height,
          prediction ? static_cast<int>(predictions_.size()) : DrawnRowCount(),
          client_width,
          SecureIndicatorWidth(),
          health_banner_visible_ && !prediction,
          HealthBannerTop(),
          HealthDetailsButtonRect(client_width),
          health_state_ == CandidateHealthState::DegradedModel,
          HealthRetryButtonRect(client_width),
          prediction,
          prediction ? 0 : first_visible_};
}

bool CandidateWindow::PostCandidatesReady() {
  return hwnd_ && PostMessageW(hwnd_, kCandidatesReadyMessage, 0, 0);
}

bool CandidateWindow::ScheduleCandidatesReady(UINT delay_ms) {
  return hwnd_ && SetTimer(hwnd_, kCandidatesReadyTimer, delay_ms, nullptr) != 0;
}

void CandidateWindow::CancelScheduledCandidatesReady() {
  if (hwnd_) KillTimer(hwnd_, kCandidatesReadyTimer);
}

bool CandidateWindow::IsVisible() const { return hwnd_ && IsWindowVisible(hwnd_); }

std::optional<CandidateWindow::NativeCandidateExposure>
CandidateWindow::GetNativeCandidateExposure() const {
  if (mode_ != Mode::Candidate || !IsVisible()) return std::nullopt;
  return native_candidate_exposure_;
}

void CandidateWindow::RecordNativeCandidateExposure() {
  const int row_count = DrawnRowCount();
  if (mode_ != Mode::Candidate || !IsVisible() || row_count <= 0) {
    InvalidateNativeCandidateExposure();
    return;
  }
  if (native_candidate_exposure_ && native_candidate_exposure_->first_row == first_visible_ &&
      native_candidate_exposure_->row_count == row_count) {
    return;
  }
#ifdef AZOOKEY_TSF_TESTING
  if (g_exposure_time_for_test != 0) {
    native_candidate_exposure_ =
        NativeCandidateExposure{g_exposure_time_for_test, first_visible_, row_count};
    return;
  }
#endif
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  if (now <= 0) {
    InvalidateNativeCandidateExposure();
    return;
  }
  native_candidate_exposure_ =
      NativeCandidateExposure{static_cast<uint64_t>(now), first_visible_, row_count};
}

void CandidateWindow::MoveSelection(int delta) {
  if (items_.empty()) return;
  int n = static_cast<int>(items_.size());
  selected_idx_ = internal::WrapCandidateSelectionIndex(selected_idx_, delta, n);
  first_visible_ = ComputeFirstVisibleRowOnPage(first_visible_, selected_idx_, n, visible_rows_);
  Repaint();
}

void CandidateWindow::SetSelected(int idx) {
  if (items_.empty()) return;
  selected_idx_ = std::clamp(idx, 0, static_cast<int>(items_.size()) - 1);
  first_visible_ = ComputeFirstVisibleRowOnPage(first_visible_, selected_idx_,
                                                static_cast<int>(items_.size()), visible_rows_);
  Repaint();
}

void CandidateWindow::Repaint() {
  // A window hidden by a failed frame retries through Show, which shows it again.
  if (render_failed_) {
    ResizeAtLastAnchor();
    return;
  }
  RECT client_rc{};
  if (!IsVisible() || !GetClientRect(hwnd_, &client_rc)) {
    InvalidateNativeCandidateExposure();
    return;
  }
  if (Render(client_rc.right, client_rc.bottom)) {
    RecordNativeCandidateExposure();
    if (on_render_result_) on_render_result_(true, on_render_result_context_);
    return;
  }
  // The surface keeps the previous frame, which no longer matches the click
  // regions; hide the window instead of taking clicks against it.
  render_failed_ = true;
  InvalidateNativeCandidateExposure();
  HideDetails();
  ShowWindow(hwnd_, SW_HIDE);
  UpdateModeProperty(false);
  if (on_render_result_) on_render_result_(false, on_render_result_context_);
}

bool CandidateWindow::Fail(const char* stage, HRESULT hr) {
  failure_stage_ = stage;
  failure_hr_ = hr;
  return false;
}

bool CandidateWindow::Render(int width, int height) {
  return RenderTo(render_, render_init_failures_, hwnd_, width, height,
                  &CandidateWindow::DrawContent);
}

void CandidateWindow::StartAppearance() {
  const bool animate = ClientAreaAnimationEnabled();
  // A failure leaves the visual at its last opacity, which every earlier fade
  // ended at 1 and a new visual starts at, so the window still appears and only
  // the fade is lost. The drawing failure state is not touched.
  const bool set = render_ && render_->engine.FadeIn(animate ? kFadeInSeconds : 0.0);
#ifdef AZOOKEY_TSF_TESTING
  last_appearance_ = animate ? AppearanceForTest::Faded : AppearanceForTest::Immediate;
  last_appearance_set_ = set;
  ++appearances_;
#else
  (void)set;
#endif
}

bool CandidateWindow::RenderTo(std::unique_ptr<RenderState>& state, int& init_failures, HWND hwnd,
                               int width, int height, DrawFn draw) noexcept {
  try {
    if (!hwnd || width <= 0 || height <= 0) return Fail("size", E_FAIL);
    if (!text_style_) return Fail("text_style", E_FAIL);
#ifdef AZOOKEY_TSF_TESTING
    if (g_render_failure_for_test == RenderFailureForTest::Draw) return Fail("injected", E_FAIL);
#endif
    // Keep the stage of the last real failure; only the attempt is skipped.
    if (!state && init_failures >= kMaxRenderInitFailures) return false;
    failure_stage_ = "";
    failure_hr_ = S_OK;
    // A lost device is rebuilt once; any other failure waits for the next frame.
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (!state) {
        auto next = std::make_unique<RenderState>();
        bool initialized = false;
#ifdef AZOOKEY_TSF_TESTING
        if (g_render_failure_for_test == RenderFailureForTest::Initialize) {
          Fail("injected", E_FAIL);
        } else
#endif
        {
          initialized = next->engine.Initialize(hwnd, SurfaceAlpha::Opaque);
          if (!initialized) Fail(next->engine.failure_stage(), next->engine.failure_hr());
        }
        if (!initialized) {
          ++init_failures;
          return false;
        }
        init_failures = 0;
        state = std::move(next);
      }
      RenderingEngine& engine = state->engine;
      bool drawn = engine.ResizeSurface(width, height);
      if (drawn) {
        ID2D1DeviceContext* context = engine.BeginDraw();
        drawn = context != nullptr;
        if (drawn) {
          (this->*draw)(context, width, height);
          drawn = engine.EndDraw();
        }
      }
      if (drawn) return true;
      Fail(engine.failure_stage(), engine.failure_hr());
      if (!IsDeviceLost(failure_hr_)) return false;
      state.reset();
    }
    return false;
  } catch (...) {
    // Never unwind into a window procedure or the TSF caller.
    state.reset();
    return Fail("exception", E_OUTOFMEMORY);
  }
}

void CandidateWindow::DrawPredictions(ID2D1DeviceContext* context, int width, int height) const {
  context->Clear(ToColorF(theme_.background));
  Painter paint(context, text_style_->factory.Get());
  if (!paint.ok()) return;
  const TextStyle& style = *text_style_;
  for (int i = 0; i < static_cast<int>(predictions_.size()); ++i) {
    const RECT row_rc = {0, i * metrics_.item_height, width, (i + 1) * metrics_.item_height};
    RECT hint_rc = row_rc;
    hint_rc.left += metrics_.horizontal_padding;
    hint_rc.right = hint_rc.left + hint_column_width_;
    // Rows past the second keep the column empty so every row starts aligned.
    if (i < static_cast<int>(std::size(kPredictionHints)))
      paint.Text(kPredictionHints[i], style.line.Get(), hint_rc, theme_.sub_text);
    RECT text_rc = row_rc;
    text_rc.left = hint_rc.right + ScaleForDpi(kBaseColumnGap, dpi_);
    text_rc.right = width - metrics_.horizontal_padding;
    // Same font fallback and ellipsis as the candidate rows (native-ui-spec §3.4, §4.2).
    paint.Text(predictions_[static_cast<size_t>(i)], style.line.Get(), text_rc, theme_.text);
  }
  paint.Frame(width, height, theme_.border);
}

void CandidateWindow::DrawContent(ID2D1DeviceContext* context, int width, int height) const {
  if (mode_ == Mode::Prediction) {
    DrawPredictions(context, width, height);
    return;
  }
  // Clear first so a failed brush still commits a defined frame.
  context->Clear(ToColorF(theme_.background));
  Painter paint(context, text_style_->factory.Get());
  if (!paint.ok()) return;
  const TextStyle& style = *text_style_;
  // Candidate text stops short of the secure indicator column.
  const int content_right = width - SecureIndicatorWidth();

  // Only the drawn range of the current page; the numbers are those on the page
  // (native-ui-spec §4.1).
  const int count = static_cast<int>(items_.size());
  const int last = first_visible_ + DrawnRowCount();
  for (int i = first_visible_; i < last; ++i) {
    const int top = (i - first_visible_) * metrics_.item_height;
    const RECT row_rc = {0, top, width, top + metrics_.item_height};
    const bool selected = i == selected_idx_;
    if (selected) paint.Fill(row_rc, theme_.selection);
    const auto& item = items_[static_cast<size_t>(i)];
    RECT surface_rc = row_rc;
    surface_rc.left += metrics_.horizontal_padding;
    surface_rc.right = surface_column_width_ > 0
                           ? std::min(content_right - metrics_.horizontal_padding,
                                      static_cast<int>(surface_rc.left) + surface_column_width_)
                           : content_right - metrics_.horizontal_padding;
    // Font fallback picks Segoe UI Emoji for emoji, drawn in color (native-ui-spec §3.4).
    paint.Text(RowNumber(i, count) + item.surface, style.line.Get(), surface_rc,
               selected ? theme_.selection_text : theme_.text);
    if (!item.description.empty()) {
      RECT description_rc = row_rc;
      description_rc.left = surface_rc.right + ScaleForDpi(kBaseColumnGap, dpi_);
      description_rc.right = content_right - metrics_.horizontal_padding;
      paint.Text(item.description, style.line.Get(), description_rc,
                 selected ? theme_.selection_text : theme_.sub_text);
    }
  }
  if (secure_indicator_visible_ && !items_.empty()) {
    // Top-right corner of the first row; drawn over that row's background.
    const RECT icon_rc{content_right, 0, width, metrics_.item_height};
    paint.Text(kSecureIndicatorText, style.centered.Get(), icon_rc,
               selected_idx_ == first_visible_ ? theme_.selection_text : theme_.text);
  }
  int notice_top = metrics_.item_height * visible_rows_;
  if (HasPositionRow()) {
    RECT position_rc = {0, notice_top, width, notice_top + metrics_.item_height};
    InflateRect(&position_rc, -metrics_.horizontal_padding, 0);
    paint.Text(PositionText(), style.line.Get(), position_rc, theme_.sub_text);
    notice_top += metrics_.item_height;
  }
  if (!notice_.empty()) {
    RECT notice_rc = {0, notice_top, width, notice_top + metrics_.item_height};
    paint.Fill(notice_rc, theme_.panel_background);
    InflateRect(&notice_rc, -metrics_.horizontal_padding, 0);
    paint.Text(notice_, style.line.Get(), notice_rc, theme_.panel_text);
  }
  if (secure_toast_visible_) {
    const int toast_top = FooterTop();
    RECT toast_rc{0, toast_top, width, toast_top + metrics_.item_height};
    paint.Fill(toast_rc, theme_.info_background);
    InflateRect(&toast_rc, -metrics_.horizontal_padding, 0);
    paint.Text(kSecureToastText, style.line.Get(), toast_rc, theme_.info_text);
  }
  if (health_banner_visible_) {
    const RECT banner_rc{0, HealthBannerTop(), width, height};
    paint.Fill(banner_rc, theme_.banner_background);
    RECT text_rc = banner_rc;
    text_rc.left += metrics_.horizontal_padding;
    text_rc.right -= metrics_.horizontal_padding;
    text_rc.top += ScaleForDpi(3, dpi_);
    text_rc.bottom = HealthBannerTextBottom(width);
    // The box holds exactly three of the font's lines, so a longer text ends in
    // an ellipsis instead of a fourth line squeezed into the rows' height.
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(CreateHealthBannerLayout(
            style.factory.Get(), style.wrapped.Get(), BannerText(health_state_),
            static_cast<FLOAT>(text_rc.right - text_rc.left),
            static_cast<FLOAT>(text_rc.bottom - text_rc.top), &layout))) {
      paint.Text(layout.Get(), text_rc, theme_.info_text);
    }
    // Framed buttons, so they read as something to press (native-ui-spec §4.1).
    const RECT details_rc = HealthDetailsButtonRect(width);
    paint.Outline(details_rc, theme_.border);
    paint.Text(L"詳細", style.centered.Get(), details_rc, theme_.info_text);
    if (health_state_ == CandidateHealthState::DegradedModel) {
      const RECT retry_rc = HealthRetryButtonRect(width);
      paint.Outline(retry_rc, theme_.border);
      paint.Text(L"再試行", style.centered.Get(), retry_rc,
                 retry_in_flight_ ? theme_.sub_text : theme_.info_text);
    }
  }
  paint.Frame(width, height, theme_.border);
}

#ifdef AZOOKEY_TSF_TESTING
bool CandidateWindow::RenderPixelsForTest(std::vector<COLORREF>* pixels, int* width,
                                          int* height) const {
  RECT client_rc{};
  if (!pixels || !width || !height || !hwnd_ || !text_style_ || !GetClientRect(hwnd_, &client_rc) ||
      client_rc.right <= 0 || client_rc.bottom <= 0)
    return false;
  const auto w = static_cast<UINT32>(client_rc.right);
  const auto h = static_cast<UINT32>(client_rc.bottom);

  ComPtr<ID3D11Device> d3d_device;
  ComPtr<IDXGIDevice> dxgi_device;
  ComPtr<ID2D1Factory1> factory;
  ComPtr<ID2D1Device> device;
  ComPtr<ID2D1DeviceContext> context;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                               &d3d_device, nullptr, nullptr)) ||
      FAILED(d3d_device.As(&dxgi_device)) ||
      FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                               reinterpret_cast<void**>(factory.GetAddressOf()))) ||
      FAILED(factory->CreateDevice(dxgi_device.Get(), &device)) ||
      FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context)))
    return false;

  const D2D1_PIXEL_FORMAT format =
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
  ComPtr<ID2D1Bitmap1> target;
  ComPtr<ID2D1Bitmap1> readback;
  if (FAILED(context->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0,
                                   D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format),
                                   &target)) ||
      FAILED(context->CreateBitmap(
          D2D1::SizeU(w, h), nullptr, 0,
          D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                  format),
          &readback)))
    return false;
  context->SetTarget(target.Get());
  context->SetDpi(96.0f, 96.0f);
  // Grayscale text keeps every non-emoji pixel neutral, so color means a color font.
  context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  context->BeginDraw();
  DrawContent(context.Get(), client_rc.right, client_rc.bottom);
  if (FAILED(context->EndDraw()) ||
      FAILED(readback->CopyFromBitmap(nullptr, target.Get(), nullptr)))
    return false;

  D2D1_MAPPED_RECT mapped{};
  if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
  pixels->assign(static_cast<size_t>(w) * h, 0);
  for (UINT32 y = 0; y < h; ++y) {
    const BYTE* row = mapped.bits + static_cast<size_t>(y) * mapped.pitch;
    for (UINT32 x = 0; x < w; ++x) {
      const BYTE* bgra = row + static_cast<size_t>(x) * 4;
      (*pixels)[static_cast<size_t>(y) * w + x] = RGB(bgra[2], bgra[1], bgra[0]);
    }
  }
  readback->Unmap();
  *width = client_rc.right;
  *height = client_rc.bottom;
  return true;
}
#endif

// static
LRESULT CALLBACK CandidateWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  CandidateWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
    self = static_cast<CandidateWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<CandidateWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  // DirectComposition draws the whole client area. This is handled here, not
  // as a case in HandleMessage: clang-cl 19 for ARM64 fails with "assembler
  // label '' can not be undefined" when that switch gains it.
  if (msg == WM_ERASEBKGND) return 1;
  // Kept out of HandleMessage for the same clang-cl 19 ARM64 failure.
  if (self && msg == WM_SETCURSOR && self->SetHandCursor(hwnd, lParam)) return TRUE;
  if (self && ((msg == WM_SETTINGCHANGE && wParam == SPI_SETWORKAREA) || msg == WM_DISPLAYCHANGE))
    self->OnWorkAreaChanged();
  if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool CandidateWindow::SetHandCursor(HWND hwnd, LPARAM lParam) {
  // The hand over the banner buttons; the keys never press them (native-ui-spec §4.1).
  if (LOWORD(lParam) != HTCLIENT || render_failed_) return false;
  POINT cursor{};
  RECT client_rc{};
  if (!GetCursorPos(&cursor) || !ScreenToClient(hwnd, &cursor) ||
      !GetClientRect(hwnd, &client_rc) ||
      !UsesHandCursor(HitTest(CurrentHitLayout(client_rc.right), cursor).target))
    return false;
  SetCursor(LoadCursorW(nullptr, IDC_HAND));
  return true;
}

void CandidateWindow::OnWorkAreaChanged() {
  // The taskbar or the resolution changed: the rows that fit and the placement
  // come from the work area, so a shown window is measured again at its anchor.
  if (!IsVisible() && !render_failed_) return;
  // The popup was placed against the old window and work area; it closes.
  HideDetails();
  ResizeAtLastAnchor();
}

LRESULT CandidateWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;

    case WM_PAINT: {
      // DirectComposition keeps the last frame; Render draws on every change.
      PAINTSTRUCT ps;
      BeginPaint(hwnd, &ps);
      EndPaint(hwnd, &ps);
      return 0;
    }

    case WM_LBUTTONDOWN: {
      // No click is taken against a frame that was not drawn.
      if (render_failed_) return 0;
      // The press is taken here, so the release comes here too (native-ui-spec
      // §4.1): a click that hides the window would otherwise hand the release to
      // the application below, which can end the composition. Hiding the window
      // keeps the capture; the release or WM_DESTROY ends it.
      SetCapture(hwnd);
      RECT client_rc{};
      GetClientRect(hwnd, &client_rc);
      const Hit hit =
          HitTest(CurrentHitLayout(client_rc.right), {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
      switch (hit.target) {
        case HitTarget::HealthDetailsButton:
          ShowDetails();
          break;
        case HitTarget::HealthRetryButton:
          if (retry_in_flight_ || !on_retry_) break;
          retry_in_flight_ = true;
          Repaint();
          try {
            on_retry_();
          } catch (...) {
            // Never unwind through a Win32 window procedure.
            retry_in_flight_ = false;
            Repaint();
          }
          break;
        case HitTarget::Candidate:
          selected_idx_ = hit.index;
          Repaint();
          if (on_click_) on_click_(hit.index);
          break;
        case HitTarget::Prediction:
          // Accepted on the press, like a candidate; there is no selection to move.
          if (on_prediction_click_) on_prediction_click_(hit.index);
          break;
        case HitTarget::None:
        case HitTarget::SecureIndicator:
        case HitTarget::HealthBanner:
          break;
      }
      return 0;
    }

    case WM_LBUTTONUP:
      // The press already acted; the release only ends the capture, wherever it is.
      if (GetCapture() == hwnd) ReleaseCapture();
      return 0;

    case WM_SETTINGCHANGE:
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
      if (msg != WM_SETTINGCHANGE || IsThemeSettingChange(wParam, lParam)) {
        UpdateTheme();
        Repaint();
        RenderDetails();
      }
      return DefWindowProcW(hwnd, msg, wParam, lParam);

    case kCandidatesReadyMessage:
      if (on_candidates_ready_) on_candidates_ready_(on_candidates_ready_context_);
      return 0;

    case WM_TIMER:
      if (wParam == kHealthBannerTimer) {
        HideHealthBanner();
        return 0;
      }
      if (wParam == kSecureToastTimer) {
        HideSecureToast();
        return 0;
      }
      if (wParam == kCandidatesReadyTimer) {
        CancelScheduledCandidatesReady();
        if (on_candidates_ready_) on_candidates_ready_(on_candidates_ready_context_);
        return 0;
      }
      return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_DPICHANGED:
      // The suggested rect is ignored: the surface size and the placement both
      // come from Show, which measures for the anchor's monitor. A change that
      // Show's own SetWindowPos causes is already measured for.
      if (showing_) return 0;
      UpdateDpi(LOWORD(wParam));
      if (IsVisible()) ResizeAtLastAnchor();
      return 0;

    case WM_DESTROY:
      InvalidateNativeCandidateExposure();
      HideDetails();
      UpdateModeProperty(false);
      // The device stack is bound to this HWND; a later Create makes a new one.
      render_.reset();
      hwnd_ = nullptr;
      return 0;

    default:
      // Use the hwnd parameter from WndProc, not the hwnd_ member: after
      // WM_DESTROY sets hwnd_ to nullptr, trailing messages (e.g. WM_NCDESTROY)
      // would otherwise forward with a null handle.
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

}  // namespace azookey::tsf
