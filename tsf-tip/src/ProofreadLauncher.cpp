#include "azookey/tsf/ProofreadLauncher.h"

#include <Objbase.h>
#include <wil/resource.h>

#include <mutex>
#include <new>
#include <optional>
#include <utility>

#include "azookey/tsf/SettingsLauncher.h"
#include "azookey/tsf/TipRuntimeLog.h"

namespace azookey::tsf {
namespace {

constexpr wchar_t kWindowClass[] = L"AzooKeyTipProofreadLauncher";
constexpr UINT kMsgFailed = WM_APP + 1;

#ifdef AZOOKEY_TSF_TESTING
testing::ProofreadLaunchExecutor g_executor_for_test = nullptr;
#endif

HRESULT LastErrorHresult() {
  const DWORD error = GetLastError();
  return error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

bool EnsureWindowClass(HINSTANCE instance, WNDPROC proc) {
  WNDCLASSEXW existing{};
  if (GetClassInfoExW(instance, kWindowClass, &existing)) return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = proc;
  wc.hInstance = instance;
  wc.lpszClassName = kWindowClass;
  return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

// The session number only: the token never reaches a log.
void LogStarted(uint64_t session_id) noexcept {
  try {
    TipRuntimeLog(TipRuntimeLogger(), logging::RuntimeLogLevel::Info, "proofread_launch",
                  {{"stage", logging::RuntimeLogSafeText("started")},
                   {"session", static_cast<int64_t>(session_id)},
                   {"process_id", static_cast<int64_t>(GetCurrentProcessId())}});
  } catch (...) {
    // Diagnostics are best-effort; the launch goes on.
  }
}

void LogFinished(uint64_t session_id, HRESULT hr) noexcept {
  try {
    TipRuntimeLog(TipRuntimeLogger(), logging::RuntimeLogLevel::Info, "proofread_launch",
                  {{"stage", logging::RuntimeLogSafeText("finished")},
                   {"session", static_cast<int64_t>(session_id)},
                   {"process_id", static_cast<int64_t>(GetCurrentProcessId())},
                   {"hr", static_cast<int64_t>(hr)}});
    // Shell errors show no dialog, so this record is the only trace of one.
    if (FAILED(hr))
      TipRuntimeLog(TipRuntimeLogger(), logging::RuntimeLogLevel::Warn,
                    "proofread_settings_launch_failed",
                    {{"session", static_cast<int64_t>(session_id)},
                     {"process_id", static_cast<int64_t>(GetCurrentProcessId())},
                     {"hr", static_cast<int64_t>(hr)}});
  } catch (...) {
    // Diagnostics are best-effort; the failure is still reported.
  }
}

struct ThreadStart {
  wil::unique_hmodule module;
  std::function<void()> body;
};

DWORD WINAPI LaunchThreadProc(void* parameter) {
  HMODULE module = nullptr;
  {
    const std::unique_ptr<ThreadStart> start(static_cast<ThreadStart*>(parameter));
    module = start->module.release();
    start->body();
  }
  // Every object of this module is gone. The host may already have unloaded
  // the TIP, so the last reference must not be dropped by code inside it.
  FreeLibraryAndExitThread(module, 0);
}

HRESULT RunOnNewThread(std::function<void()> body) {
#ifdef AZOOKEY_TSF_TESTING
  if (g_executor_for_test) return g_executor_for_test(std::move(body));
#endif
  auto start = std::make_unique<ThreadStart>();
  start->body = std::move(body);
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                          reinterpret_cast<LPCWSTR>(&LaunchThreadProc), start->module.put()))
    return LastErrorHresult();
  const wil::unique_handle thread(
      CreateThread(nullptr, 0, &LaunchThreadProc, start.get(), 0, nullptr));
  if (!thread) return LastErrorHresult();
  // The thread owns it now.
  static_cast<void>(start.release());
  return S_OK;
}

}  // namespace

struct ProofreadLauncher::State {
  struct Launch {
    uint64_t session_id{0};
    std::string token;
  };
  std::mutex mutex;
  // Where failures go; null when nobody is left to hear them.
  HWND notify{nullptr};
  bool running{false};
  std::optional<Launch> pending;
  // A newer failure may replace an unread one: a launch is requested only
  // after the session of the previous one ended.
  std::optional<uint64_t> failed_session;
};

ProofreadLauncher::~ProofreadLauncher() { Destroy(); }

HRESULT ProofreadLauncher::EnsureWindow() {
  if (!state_) state_ = std::make_shared<State>();
  if (hwnd_) return S_OK;
  HINSTANCE instance = nullptr;
  if (!GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&ProofreadLauncher::WindowProc), &instance) ||
      !EnsureWindowClass(instance, &ProofreadLauncher::WindowProc))
    return LastErrorHresult();
  hwnd_ = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance,
                          nullptr);
  if (!hwnd_) return LastErrorHresult();
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  std::lock_guard lock(state_->mutex);
  state_->notify = hwnd_;
  return S_OK;
}

HRESULT ProofreadLauncher::Request(uint64_t session_id, std::string token,
                                   FailureCallback callback, void* context) noexcept {
  HRESULT hr = E_FAIL;
  bool owns_run = false;
  try {
    hr = EnsureWindow();
    if (FAILED(hr)) return hr;
    callback_ = callback;
    context_ = context;
    {
      std::lock_guard lock(state_->mutex);
      state_->pending = State::Launch{session_id, std::move(token)};
      if (state_->running) return S_OK;
      state_->running = true;
      owns_run = true;
    }
    // Not under the lock: a test executor may run the launch right here.
    hr = RunOnNewThread([state = state_] { RunLaunches(*state); });
  } catch (const std::bad_alloc&) {
    hr = E_OUTOFMEMORY;
  } catch (...) {
    hr = E_FAIL;
  }
  if (FAILED(hr) && owns_run) {
    std::lock_guard lock(state_->mutex);
    state_->running = false;
    state_->pending.reset();
  }
  return hr;
}

void ProofreadLauncher::CancelPending() noexcept {
  if (!state_) return;
  std::lock_guard lock(state_->mutex);
  state_->pending.reset();
}

void ProofreadLauncher::Destroy() noexcept {
  if (state_) {
    std::lock_guard lock(state_->mutex);
    state_->pending.reset();
    state_->failed_session.reset();
    state_->notify = nullptr;
  }
  if (!hwnd_) return;
  // A message already posted finds no launcher and is dropped.
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
  DestroyWindow(hwnd_);
  hwnd_ = nullptr;
}

#ifdef AZOOKEY_TSF_TESTING
bool ProofreadLauncher::idle_for_test() const {
  if (!state_) return true;
  std::lock_guard lock(state_->mutex);
  return !state_->running;
}
#endif

void ProofreadLauncher::RunLaunches(State& state) noexcept {
  const HRESULT com_hr =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  for (;;) {
    State::Launch launch;
    {
      std::lock_guard lock(state.mutex);
      if (!state.pending) {
        state.running = false;
        break;
      }
      launch = std::move(*state.pending);
      state.pending.reset();
    }
    HRESULT hr = com_hr;
    if (SUCCEEDED(hr)) {
      LogStarted(launch.session_id);
      hr = LaunchSettingsApplicationForProofread(launch.token);
    }
    LogFinished(launch.session_id, hr);
    if (SUCCEEDED(hr)) continue;
    std::lock_guard lock(state.mutex);
    if (!state.notify) continue;
    state.failed_session = launch.session_id;
    // An undeliverable failure leaves the session to its idle limit.
    PostMessageW(state.notify, kMsgFailed, 0, 0);
  }
  if (SUCCEEDED(com_hr)) CoUninitialize();
}

LRESULT CALLBACK ProofreadLauncher::WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* launcher = reinterpret_cast<ProofreadLauncher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (launcher && msg == kMsgFailed) {
    std::optional<uint64_t> failed;
    {
      std::lock_guard lock(launcher->state_->mutex);
      failed = std::exchange(launcher->state_->failed_session, std::nullopt);
    }
    // May destroy the launcher; nothing touches it afterwards.
    if (failed) launcher->callback_(launcher->context_, *failed);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

#ifdef AZOOKEY_TSF_TESTING
namespace testing {

void SetProofreadLaunchExecutorForTest(ProofreadLaunchExecutor executor) {
  g_executor_for_test = executor;
}

}  // namespace testing
#endif

}  // namespace azookey::tsf
