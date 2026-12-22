#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "azookey/tsf/ThemeColors.h"

struct ID2D1DeviceContext;

namespace azookey::tsf {

struct CandidateViewItem {
  std::wstring surface;
  std::wstring description;
  std::shared_ptr<const std::string> exposure_id{};
  uint32_t response_index{};
};

enum class CandidateHealthState { Healthy, DegradedSimple, DegradedModel, SafeMode };

// Popup window that displays the IME candidate list.
// Must be created and used on the same thread (no internal locking).
class CandidateWindow {
 public:
  CandidateWindow();
  ~CandidateWindow();

  CandidateWindow(const CandidateWindow&) = delete;
  CandidateWindow& operator=(const CandidateWindow&) = delete;

  // Create the underlying HWND. Call once after the TIP is activated.
  bool Create();
  void Destroy();

  // Show with the given items below the anchor's bottom-left, or above its top
  // when the room below is the smaller (native-ui-spec §4.1). The anchor is the
  // rect ShowPredictions takes: the composition's text extent, or a caret rect
  // when the app reports none (legacy-parity-spec §3.2, §9.2). An anchor with no
  // height is a caret point, the caret's bottom-left: caret_gap stands in for the
  // caret's height. selected_idx is clamped to [0, items.size()).
  void Show(RECT anchor, const std::vector<CandidateViewItem>& items, int selected_idx,
            std::wstring notice = {});
  void Show(POINT pt, const std::vector<CandidateViewItem>& items, int selected_idx,
            std::wstring notice = {}) {
    Show(RECT{pt.x, pt.y, pt.x, pt.y}, items, selected_idx, std::move(notice));
  }
  void Hide();
  bool IsVisible() const;

  struct NativeCandidateExposure {
    uint64_t shown_at_ms;
    int first_row;
    int row_count;
  };
  std::optional<NativeCandidateExposure> GetNativeCandidateExposure() const;
  void InvalidateNativeCandidateExposure() { native_candidate_exposure_.reset(); }

  // Prediction mode (native-ui-spec §4.2): the same window shows up to
  // kMaxPredictions predictions, with a key hint column instead of numbers and
  // no selection, notice, secure toast, health banner or lock. 'anchor' is the
  // composition's text extent in screen pixels (or the caret rect when the app
  // reports none); the window opens below its bottom-left, or above its top when
  // that overflows (legacy-parity-spec §3.2). Show switches back to candidate
  // mode; the two modes are never drawn together. Empty predictions hide the
  // window while it is in prediction mode and are ignored in candidate mode.
  static constexpr int kMaxPredictions = 5;
  enum class Mode { Candidate, Prediction };
  void ShowPredictions(RECT anchor, const std::vector<std::wstring>& predictions);
  Mode mode() const { return mode_; }
  // True only while prediction rows are actually on screen; a frame that failed
  // to draw keeps the window hidden and this false (native-ui-spec §4.2).
  bool IsShowingPredictions() const { return mode_ == Mode::Prediction && IsVisible(); }
  HWND handle() const { return hwnd_; }
  UINT dpi() const { return dpi_; }
  int GetPredictionCount() const { return static_cast<int>(predictions_.size()); }
  // Window property for observers in other processes (compat-test): 1 while
  // candidate rows are on screen, 2 while predictions are, absent while hidden.
  static constexpr wchar_t kModeProperty[] = L"azooKey.CandidateWindowMode";
  static constexpr UINT_PTR kModePropertyCandidate = 1;
  static constexpr UINT_PTR kModePropertyPrediction = 2;
  // Invoked when the user presses the left button on a prediction row.
  using OnPredictionClickFn = std::function<void(int idx)>;
  void SetOnPredictionClick(OnPredictionClickFn fn) { on_prediction_click_ = std::move(fn); }

  // Stage and HRESULT of the most recent drawing failure (native-ui-spec §4.1);
  // empty and S_OK after a committed frame. Never drawn content.
  const char* failure_stage() const { return failure_stage_; }
  HRESULT failure_hr() const { return failure_hr_; }
  // Runs on the owning UI thread after the candidate frame's visibility is settled.
  using OnRenderResultFn = void (*)(bool drawn, void* context) noexcept;
  void SetOnRenderResult(OnRenderResultFn fn, void* context) {
    on_render_result_ = fn;
    on_render_result_context_ = context;
  }
  void ShowHealthBanner(CandidateHealthState state);
  void HideHealthBanner();
  // Brings back a banner that a re-show of the window hid, for whatever is left
  // of its five seconds. No-op once that time has passed or the state is Healthy.
  void ResumeHealthBanner();
  bool IsHealthBannerVisible() const { return health_banner_visible_; }
  void SetRetryInFlight(bool in_flight);
  // M46 secure indicator: a small lock at the window's right edge while secure,
  // and a one-line toast that hides itself after five seconds.
  void SetSecureIndicator(bool visible);
  void ShowSecureToast();
  void HideSecureToast();
  // Brings back a toast that a re-show of the window hid, for whatever is left
  // of its five seconds. No-op once that time has passed.
  void ResumeSecureToast();
  bool IsSecureToastVisible() const { return secure_toast_visible_; }
  using OnRetryFn = std::function<void()>;
  void SetOnRetry(OnRetryFn fn) { on_retry_ = std::move(fn); }
  // Screen rect for the window: below the anchor, flipped above the caret when it
  // would overflow the bottom of the work area, and kept inside the work area.
  // An empty work area leaves the window at the anchor.
  static RECT ComputePlacement(POINT anchor, RECT work_area, int width, int height, int caret_gap);
  // Screen rect for the details popup: below the candidate window, or above it
  // when there is no room, kept inside the work area.
  static RECT ComputeDetailsPlacement(RECT candidate, RECT work_area, int width, int height);

  // What a left click at a client point lands on.
  enum class HitTarget {
    None,
    Candidate,
    Prediction,
    SecureIndicator,
    HealthBanner,
    HealthDetailsButton,
    HealthRetryButton,
  };
  struct Hit {
    HitTarget target;
    int index;  // Candidate or prediction row; -1 for every other target.
  };
  // The click regions of one shown window, in client pixels.
  struct HitLayout {
    int item_height;
    int item_count;
    int client_width;
    int secure_indicator_width;  // 0 when the lock is hidden.
    bool health_banner_visible;
    int health_banner_top;
    RECT details_button;
    bool has_retry_button;
    RECT retry_button;
    // Rows are predictions (native-ui-spec §4.2): no lock and no banner.
    bool prediction_mode{false};
    // Index of the candidate in the top drawn row; item_count rows are drawn.
    int first_index{0};
  };
  static Hit HitTest(const HitLayout& layout, POINT point);
  // The banner buttons show the hand cursor while the pointer is over them.
  static bool UsesHandCursor(HitTarget target) {
    return target == HitTarget::HealthDetailsButton || target == HitTarget::HealthRetryButton;
  }
  // Width of the details popup: the candidate window's, kept within 320 to 480
  // pixels at 96 DPI (native-ui-spec §4.1).
  static int ComputeDetailsWidth(int candidate_width, UINT dpi);
  // Height of the health banner: its measured text lines, at most three, and one
  // row of buttons.
  static int ComputeHealthBannerHeight(int text_lines, int item_height);

  // How many of `count` candidate rows fit (native-ui-spec §4.1): every row when
  // the rows, the other_height of the elements below them and, with
  // position_row (a list of more than one page), the position row fit
  // work_height; otherwise as many as fit above one position row, and at least one.
  static int ComputeVisibleRows(int count, int item_height, int other_height, int work_height,
                                bool position_row = false);
  // The height the candidate window may take (native-ui-spec §4.1): the larger of
  // the room below the anchor point (the anchor's bottom-left) and the room above
  // flip_gap over it (the anchor's top), within the work area. ComputePlacement
  // puts a window of at most this height on that side, clear of the anchor, and
  // never moves it up against the top of the work area. At least 1; 0 for an empty
  // work area, which ComputeVisibleRows reads as nothing to fit into.
  static int ComputeFitHeight(POINT anchor, RECT work_area, int flip_gap);
  // The candidate in the top drawn row: the previous range, moved only as far as
  // it takes to include the selection, within [0, count - visible_rows].
  static int ComputeFirstVisibleRow(int previous_first, int selected, int count, int visible_rows);
  // The same within the page of nine holding the selection (M68, native-ui-spec
  // §4.1), in indexes of the full list: the range moves only as far as it takes
  // to include the selection, and stays on the selection's page.
  static int ComputeFirstVisibleRowOnPage(int previous_first, int selected, int count,
                                          int visible_rows);
  // The number at the head of candidate row `index` of `count`: its place on its
  // page of nine, 1 to 9, never the place in the full list (native-ui-spec §4.1).
  static int ComputeRowNumber(int index, int count);

  // Move selection by delta (+1 = down, -1 = up). Wraps around.
  void MoveSelection(int delta);
  void SetSelected(int idx);
  int GetSelected() const { return selected_idx_; }
  int GetCount() const { return static_cast<int>(items_.size()); }
  // The drawn range, within the current page: row slots from GetFirstVisibleRow
  // (an index of the full list). The last page leaves its empty slots undrawn,
  // so GetDrawnRowCount may be fewer than GetVisibleRowCount.
  int GetFirstVisibleRow() const { return first_visible_; }
  int GetVisibleRowCount() const { return visible_rows_; }
  int GetDrawnRowCount() const { return DrawnRowCount(); }

  // Invoked when the user left-clicks a candidate row.
  using OnClickFn = std::function<void(int idx)>;
  void SetOnClick(OnClickFn fn) { on_click_ = std::move(fn); }

  // Posted from non-UI threads when cached candidates become available.
  using OnCandidatesReadyFn = void (*)(void* context);
  void SetOnCandidatesReady(OnCandidatesReadyFn fn, void* context) {
    on_candidates_ready_ = fn;
    on_candidates_ready_context_ = context;
  }
  // False when no message could be posted (no window, or a full queue).
  bool PostCandidatesReady();
  bool ScheduleCandidatesReady(UINT delay_ms);
  void CancelScheduledCandidatesReady();

#ifdef AZOOKEY_TSF_TESTING
  struct LayoutMetricsForTest {
    int item_height;
    int horizontal_padding;
    int max_width;
    int caret_gap;
    int min_text_width;
    int extra_width;
  };

  struct ColumnLayoutForTest {
    int surface_width;
    int column_gap;
    int content_width;
  };

  static LayoutMetricsForTest ComputeLayoutMetricsForTest(UINT dpi);
  static ColumnLayoutForTest ComputeColumnLayoutForTest(int max_surface_width,
                                                        int max_description_width, UINT dpi);
  LayoutMetricsForTest current_metrics_for_test() const {
    return {metrics_.item_height, metrics_.horizontal_padding, metrics_.max_width,
            metrics_.caret_gap,   metrics_.min_text_width,     metrics_.extra_width};
  }
  const std::vector<CandidateViewItem>& items_for_test() const { return items_; }
  HWND hwnd_for_test() const { return hwnd_; }
  const ThemeColors& theme_for_test() const { return theme_; }
  const std::wstring& notice_for_test() const { return notice_; }
  bool secure_indicator_visible_for_test() const { return secure_indicator_visible_; }
  bool secure_toast_visible_for_test() const { return secure_toast_visible_; }
  bool health_banner_visible_for_test() const { return health_banner_visible_; }
  CandidateHealthState health_state_for_test() const { return health_state_; }
  int footer_top_for_test() const { return FooterTop(); }
  // The position row's text ("12/20"); empty while there is no position row.
  std::wstring position_text_for_test() const {
    return HasPositionRow() ? PositionText() : std::wstring{};
  }
  int health_banner_top_for_test() const { return HealthBannerTop(); }
  int health_banner_height_for_test() const { return HealthBannerHeight(); }
  int health_banner_lines_for_test() const { return health_banner_lines_; }
  int health_banner_text_bottom_for_test(int width) const { return HealthBannerTextBottom(width); }
  // Stands in for the banner text of every state; empty restores the real text.
  static void SetHealthBannerTextForTest(const std::wstring& text);
  RECT health_details_button_for_test(int width) const { return HealthDetailsButtonRect(width); }
  RECT health_retry_button_for_test(int width) const { return HealthRetryButtonRect(width); }
  HWND details_hwnd_for_test() const { return details_hwnd_; }
  // Hit test against the window's current client width.
  Hit HitTestForTest(POINT point) const;
  // Pretends every monitor has this DPI; 0 restores the real lookup.
  static void SetMonitorDpiForTest(UINT dpi);
  // The point the last Show or ShowPredictions picked its monitor at.
  static POINT LastMonitorPointForTest();
  // Stands in for the work area of every monitor; an empty rect restores it.
  static void SetWorkAreaForTest(RECT work_area);
  // Draws the current content offscreen at the client size with grayscale text
  // and returns the pixels row by row as RGB values.
  bool RenderPixelsForTest(std::vector<COLORREF>* pixels, int* width, int* height) const;
  enum class RenderFailureForTest { None, Initialize, Draw };
  // Makes RenderingEngine initialization, or every frame, fail until reset.
  static void SetRenderFailureForTest(RenderFailureForTest failure);
  // Overrides the wall clock for exposure timestamps. Zero restores the system clock.
  static void SetExposureTimeForTest(uint64_t shown_at_ms);
  int render_init_failures_for_test() const { return render_init_failures_; }
  // Draws through the production path (RenderingEngine and the DComp surface)
  // at the client size; true when the frame was committed.
  bool RenderForTest();
  bool ShowDetailsForTest() { return ShowDetails(); }
  bool RenderDetailsForTest() { return RenderDetails(); }
  bool details_visible_for_test() const { return details_hwnd_ && IsWindowVisible(details_hwnd_); }
  // How the last Show that made the window appear set its opacity (native-ui-spec
  // §6.1 / §6.3); None until then. A Show of a visible window leaves it as is.
  enum class AppearanceForTest { None, Faded, Immediate };
  AppearanceForTest last_appearance_for_test() const { return last_appearance_; }
  int appearances_for_test() const { return appearances_; }
  // Whether the last appearance's RenderingEngine::FadeIn succeeded.
  bool last_appearance_set_for_test() const { return last_appearance_set_; }
  // Stands in for SPI_GETCLIENTAREAANIMATION: -1 reads the system, 0 off, 1 on.
  static void SetClientAreaAnimationForTest(int enabled);
#endif

 private:
  struct LayoutMetrics {
    int item_height;
    int horizontal_padding;
    int max_width;
    int caret_gap;
    int min_text_width;
    int extra_width;
  };

  struct ColumnLayout {
    int surface_width;
    int column_gap;
    int content_width;
  };

  static constexpr UINT kDefaultDpi = USER_DEFAULT_SCREEN_DPI;
  static constexpr int kBaseItemHeight = 24;
  static constexpr int kBaseHorzPad = 8;
  static constexpr int kBaseMaxWidth = 400;
  static constexpr int kBaseCaretGap = 20;
  static constexpr int kBaseMinTextWidth = 60;
  static constexpr int kBaseExtraWidth = 4;
  static constexpr int kBaseMaxSurfaceWidth = 220;
  static constexpr int kBaseColumnGap = 12;
  static constexpr UINT kCandidatesReadyMessage = WM_APP + 0x4b1;
  static constexpr UINT_PTR kCandidatesReadyTimer = 0x4b2;
  static constexpr UINT_PTR kHealthBannerTimer = 0x4b3;
  static constexpr UINT kHealthBannerDurationMs = 5000;
  static constexpr UINT_PTR kSecureToastTimer = 0x4b4;
  static constexpr UINT kSecureToastDurationMs = 5000;
  static constexpr int kBaseSecureIndicatorWidth = 24;
  // [詳細] and [再試行] side by side with the padding fill this width.
  static constexpr int kBaseBannerMinWidth = 240;
  static constexpr int kBaseBannerButtonWidth = 108;
  static constexpr int kBaseBannerButtonGap = 8;
  static constexpr int kMaxBannerLines = 3;
  static constexpr int kBaseDetailsMinWidth = 320;
  static constexpr int kBaseDetailsMaxWidth = 480;

  HWND hwnd_{nullptr};
  HWND details_hwnd_{nullptr};
  UINT dpi_{kDefaultDpi};
  struct TextStyle;
  struct RenderState;
  std::unique_ptr<TextStyle> text_style_;
  std::unique_ptr<RenderState> render_;
  std::unique_ptr<RenderState> details_render_;
  const char* failure_stage_{""};
  HRESULT failure_hr_{S_OK};
  bool showing_{false};  // Show is moving and sizing the window.
  // The last frame failed, so the window is hidden while it should be shown.
  bool render_failed_{false};
  int render_init_failures_{0};
  LayoutMetrics metrics_{kBaseItemHeight, kBaseHorzPad,      kBaseMaxWidth,
                         kBaseCaretGap,   kBaseMinTextWidth, kBaseExtraWidth};
  std::vector<CandidateViewItem> items_;
  std::wstring notice_;
  int surface_column_width_{0};
  int selected_idx_{0};
  int first_visible_{0};
  // Row slots of one page (native-ui-spec §4.1); fewer than the page holds, or a
  // second page, adds the position row.
  int visible_rows_{0};
  std::optional<NativeCandidateExposure> native_candidate_exposure_;
  Mode mode_{Mode::Candidate};
  std::vector<std::wstring> predictions_;
  int hint_column_width_{0};  // Prediction mode: the key hint column.
  OnClickFn on_click_;
  OnPredictionClickFn on_prediction_click_;
  OnRetryFn on_retry_;
  ThemeColors theme_{kLightTheme};
  CandidateHealthState health_state_{CandidateHealthState::Healthy};
  bool health_banner_visible_{false};
  int health_banner_lines_{1};        // Measured lines of the banner text at the window width.
  ULONGLONG health_banner_until_{0};  // GetTickCount64 deadline of the last banner.
  bool retry_in_flight_{false};
  bool secure_indicator_visible_{false};
  bool secure_toast_visible_{false};
  ULONGLONG secure_toast_until_{0};  // GetTickCount64 deadline of the last toast.
  RECT last_anchor_{0, 0, 0, 0};
  RECT last_prediction_anchor_{0, 0, 0, 0};
  OnCandidatesReadyFn on_candidates_ready_{nullptr};
  void* on_candidates_ready_context_{nullptr};
  OnRenderResultFn on_render_result_{nullptr};
  void* on_render_result_context_{nullptr};
#ifdef AZOOKEY_TSF_TESTING
  AppearanceForTest last_appearance_{AppearanceForTest::None};
  int appearances_{0};
  bool last_appearance_set_{false};
#endif

  static int ScaleForDpi(int value, UINT dpi);
  static LayoutMetrics ComputeLayoutMetrics(UINT dpi);
  static ColumnLayout ComputeColumnLayout(int max_surface_width, int max_description_width,
                                          UINT dpi);
  static UINT DpiForMonitor(HMONITOR monitor, HWND fallback_hwnd);
  static ATOM RegisterWindowClass();
  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  static LRESULT CALLBACK DetailsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  // hwnd is the HWND from the WndProc delivery (authoritative; hwnd_ may be
  // null after WM_DESTROY, but trailing messages like WM_NCDESTROY still need
  // a valid handle for DefWindowProcW).
  LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  // True when the pointer is over a banner button and the hand cursor was set.
  bool SetHandCursor(HWND hwnd, LPARAM lParam);
  void OnWorkAreaChanged();
  void UpdateDpi(UINT dpi);
  void UpdateTheme();
  void Repaint();
  int MeasureText(const std::wstring& text) const;
  // Lines and height of text wrapped at this width with the banner format.
  int MeasureWrappedLines(const std::wstring& text, int width) const;
  int MeasureWrappedHeight(const std::wstring& text, int width) const;
  // Draws the window at this client size and commits it (native-ui-spec §4.1).
  bool Render(int width, int height);
  // Fades a window that is about to appear in, or shows it at full opacity when
  // the system turns client area animations off (native-ui-spec §6.1 / §6.3).
  void StartAppearance();
  using DrawFn = void (CandidateWindow::*)(ID2D1DeviceContext*, int, int) const;
  // init_failures counts failed Initialize calls in a row; at the limit the
  // device stack is not created again.
  bool RenderTo(std::unique_ptr<RenderState>& state, int& init_failures, HWND hwnd, int width,
                int height, DrawFn draw) noexcept;
  static std::unique_ptr<TextStyle> CreateTextStyle(UINT dpi) noexcept;
  void DrawContent(ID2D1DeviceContext* context, int width, int height) const;
  void DrawPredictions(ID2D1DeviceContext* context, int width, int height) const;
  // Sets kModeProperty for the mode on screen, or removes it.
  void UpdateModeProperty(bool on_screen);
  // Places, draws and shows the window at this size; shared by both modes.
  void PresentAt(POINT pt, RECT work_area, int width, int height, int flip_gap);
  void RecordNativeCandidateExposure();
  bool RenderDetails();
  void DrawDetails(ID2D1DeviceContext* context, int width, int height) const;
  bool Fail(const char* stage, HRESULT hr);
  void ResizeAtLastAnchor();
  bool ShowDetails();
  void HideDetails();
  int HealthBannerHeight() const;
  // Bottom of the banner text box: the first three of the font's lines.
  int HealthBannerTextBottom(int width) const;
  // The "3/12" row below the candidate rows when not every candidate is drawn.
  bool HasPositionRow() const;
  // Rows drawn from first_visible_: the slots, less the last page's empty ones.
  int DrawnRowCount() const;
  std::wstring PositionText() const;
  // Candidate rows, the position row and the notice row end here; the secure
  // toast row, then the health banner, stack below it.
  int FooterTop() const;
  int HealthBannerTop() const;
  int SecureIndicatorWidth() const;
  RECT HealthDetailsButtonRect(int width) const;
  RECT HealthRetryButtonRect(int width) const;
  HitLayout CurrentHitLayout(int client_width) const;
};

}  // namespace azookey::tsf
