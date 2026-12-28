#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace azookey::tsf {

// Opens the settings app on a batch correction session (proofread-view-spec
// §2.4) from a thread of its own: ShellExecuteExW may run a message loop or
// call into the application, which must not happen inside its key handling.
// The members run on the TSF UI thread. Launches run one at a time in request
// order, so the settings app sees the newest session last.
class ProofreadLauncher final {
 public:
  // The launch for `session_id` failed. Runs on the UI thread, never after
  // Destroy; the session may have ended since.
  using FailureCallback = void (*)(void* context, uint64_t session_id) noexcept;

  ProofreadLauncher() = default;
  ~ProofreadLauncher();
  ProofreadLauncher(const ProofreadLauncher&) = delete;
  ProofreadLauncher& operator=(const ProofreadLauncher&) = delete;

  // Queues a launch and replaces one that has not started yet. A failure
  // return means that nothing is queued and no callback follows.
  HRESULT Request(uint64_t session_id, std::string token, FailureCallback callback,
                  void* context) noexcept;
  // Drops the launch that has not started yet. A running one goes on.
  void CancelPending() noexcept;
  // CancelPending, and no callback runs after this returns. Does not wait for
  // a running launch: its thread keeps this module loaded until it ends.
  void Destroy() noexcept;
#ifdef AZOOKEY_TSF_TESTING
  bool idle_for_test() const;
#endif

 private:
  struct State;
  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
  static void RunLaunches(State& state) noexcept;
  HRESULT EnsureWindow();

  HWND hwnd_{nullptr};
  FailureCallback callback_{nullptr};
  void* context_{nullptr};
  // Shared with the launch thread, which may outlive this object.
  std::shared_ptr<State> state_;
};

#ifdef AZOOKEY_TSF_TESTING
namespace testing {

// Runs `body` instead of a new thread. nullptr restores the thread.
using ProofreadLaunchExecutor = HRESULT (*)(std::function<void()> body);
void SetProofreadLaunchExecutorForTest(ProofreadLaunchExecutor executor);

}  // namespace testing
#endif

}  // namespace azookey::tsf
