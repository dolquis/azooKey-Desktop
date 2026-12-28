#pragma once

#include <Windows.h>
#include <shellapi.h>

#include <string>
#include <string_view>

namespace azookey::tsf {

// A non-empty `pane` adds `--pane <pane>` (docs/sideload-packaging-spec.md §3.2);
// ITfFnConfigure::Show passes none.
HRESULT LaunchSettingsApplication(HWND parent, LANGID langid, REFGUID profile,
                                  std::wstring_view pane = {});
// Opens the batch correction view of the settings app on a session pipe
// (proofread-view-spec §2). Only the token is on the command line. For a thread
// of its own: returns once the launch is done, and a failure shows no dialog.
HRESULT LaunchSettingsApplicationForProofread(std::string_view session_token);
// azookey_settings.exe next to this module (or the test override).
HRESULT ResolveSettingsExecutable(std::wstring* executable);

#ifdef AZOOKEY_TSF_TESTING
namespace testing {

using ShellExecuteExFn = BOOL(WINAPI*)(SHELLEXECUTEINFOW*);

void SetSettingsLauncherForTest(std::wstring executable, ShellExecuteExFn shell_execute);
void ClearSettingsLauncherForTest();

}  // namespace testing
#endif

}  // namespace azookey::tsf
