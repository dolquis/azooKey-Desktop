#include <Ole2.h>
#include <UIAutomation.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <thread>
#include <vector>

#include "runner/CaseSelection.h"
#include "runner/CompatTypes.h"
#include "runner/EditorFocus.h"
#include "runner/ReportWriter.h"
#include "runner/Scenario.h"
#include "runner/ScreenshotCapture.h"
#include "runner/TargetConfigLoader.h"
#include "runner/WindowOwnership.h"

namespace azookey::compat_test {
namespace {

// The TIP shows candidates and predictions in one window and marks which rows
// are on screen with this property (tsf-tip/include/azookey/tsf/CandidateWindow.h).
constexpr wchar_t kCandidateWindowModeProperty[] = L"azooKey.CandidateWindowMode";
constexpr UINT_PTR kCandidateWindowModePrediction = 2;

// Keep the file handle open so that rotation cannot make an old offset refer to a new file.
class ScenarioTipLog {
 public:
  ScenarioTipLog() {
    wchar_t local_app_data[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data,
                                                 static_cast<DWORD>(std::size(local_app_data)));
    if (length == 0 || length >= std::size(local_app_data)) return;
    SYSTEMTIME now{};
    GetSystemTime(&now);
    wchar_t name[32]{};
    if (swprintf_s(name, L"tip-%04u%02u%02u.jsonl", static_cast<unsigned>(now.wYear),
                   static_cast<unsigned>(now.wMonth), static_cast<unsigned>(now.wDay)) < 0) {
      return;
    }
    path_ = std::filesystem::path(local_app_data) / L"azooKey" / L"logs" / name;
    file_ = Open();
    if (file_ == INVALID_HANDLE_VALUE) {
      const DWORD error = GetLastError();
      new_file_allowed_ = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    } else {
      offset_valid_ = GetFileSizeEx(file_, &offset_) != FALSE;
    }
  }

  ~ScenarioTipLog() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
  }
  ScenarioTipLog(const ScenarioTipLog&) = delete;
  ScenarioTipLog& operator=(const ScenarioTipLog&) = delete;

  std::vector<std::string> Events(DWORD target_process_id) {
    if (target_process_id == 0) return {};
    if (new_file_allowed_) {
      file_ = Open();
      offset_valid_ = file_ != INVALID_HANDLE_VALUE;
      new_file_allowed_ = false;
    }
    LARGE_INTEGER end{};
    if (!offset_valid_ || !GetFileSizeEx(file_, &end) || end.QuadPart < offset_.QuadPart ||
        end.QuadPart - offset_.QuadPart > 1024 * 1024) {
      return {};
    }
    const auto count = static_cast<DWORD>(end.QuadPart - offset_.QuadPart);
    if (count == 0 || !SetFilePointerEx(file_, offset_, nullptr, FILE_BEGIN)) return {};
    std::string bytes(count, '\0');
    DWORD read = 0;
    if (!ReadFile(file_, bytes.data(), count, &read, nullptr) || read != count) return {};
    return ScenarioTipEvents(bytes, target_process_id);
  }

 private:
  HANDLE Open() const {
    return CreateFileW(path_.c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  }

  std::filesystem::path path_;
  HANDLE file_{INVALID_HANDLE_VALUE};
  LARGE_INTEGER offset_{};
  bool offset_valid_{false};
  bool new_file_allowed_{false};
};

template <typename T>
void SafeRelease(T*& value) {
  if (value) {
    value->Release();
    value = nullptr;
  }
}

bool IsConfiguredWindow(HWND window, const TargetConfig& target) {
  if (!IsWindowVisible(window)) return false;
  wchar_t class_name[256]{};
  if (GetClassNameW(window, class_name, static_cast<int>(std::size(class_name))) <= 0) return false;
  return std::find(target.window_classes.begin(), target.window_classes.end(), class_name) !=
         target.window_classes.end();
}

std::set<HWND> SnapshotTargetWindows(const TargetConfig& target) {
  struct Data {
    const TargetConfig* target;
    std::set<HWND>* windows;
  } data{&target, nullptr};
  std::set<HWND> windows;
  data.windows = &windows;
  EnumWindows(
      [](HWND window, LPARAM param) -> BOOL {
        auto* data = reinterpret_cast<Data*>(param);
        if (IsConfiguredWindow(window, *data->target)) data->windows->insert(window);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&data));
  return windows;
}

bool TargetExecutableMatches(HWND window, const TargetConfig& target, DWORD launched_process_id) {
  DWORD process_id = 0;
  GetWindowThreadProcessId(window, &process_id);
  if (process_id == launched_process_id) return true;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
  wchar_t image_path[32768]{};
  DWORD image_path_size = static_cast<DWORD>(std::size(image_path));
  const bool image_matches = process &&
                             QueryFullProcessImageNameW(process, 0, image_path, &image_path_size) &&
                             IsTargetImage(image_path, target);
  if (process) CloseHandle(process);
  return image_matches;
}

bool TargetTitleMatches(HWND window, const TargetConfig& target) {
  if (target.title_contains.empty()) return true;
  wchar_t title[1024]{};
  const int length = GetWindowTextW(window, title, static_cast<int>(std::size(title)));
  return length > 0 && IsTargetTitle(std::wstring_view(title, static_cast<size_t>(length)), target);
}

bool ContainsCaseInsensitive(std::wstring_view text, std::wstring_view needle) {
  if (needle.empty() || needle.size() > text.size()) return false;
  return std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                     [](wchar_t left, wchar_t right) {
                       return std::towlower(left) == std::towlower(right);
                     }) != text.end();
}

bool TemporaryDocumentIsSelected(IUIAutomation* automation, HWND window,
                                 const std::filesystem::path& temporary_document) {
  if (!automation || temporary_document.empty()) return false;
  const auto filename = temporary_document.filename().wstring();
  const auto stem = temporary_document.stem().wstring();
  const auto matches_document = [&](std::wstring_view name) {
    return ContainsCaseInsensitive(name, filename) || ContainsCaseInsensitive(name, stem);
  };

  IUIAutomationElement* root = nullptr;
  if (SUCCEEDED(automation->ElementFromHandle(window, &root)) && root) {
    VARIANT type_value;
    VariantInit(&type_value);
    type_value.vt = VT_I4;
    type_value.lVal = UIA_TabItemControlTypeId;
    IUIAutomationCondition* condition = nullptr;
    IUIAutomationElementArray* tabs = nullptr;
    if (SUCCEEDED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId, type_value,
                                                      &condition)) &&
        condition && SUCCEEDED(root->FindAll(TreeScope_Descendants, condition, &tabs)) && tabs) {
      int length = 0;
      tabs->get_Length(&length);
      for (int index = 0; index < length; ++index) {
        IUIAutomationElement* tab = nullptr;
        if (FAILED(tabs->GetElement(index, &tab)) || !tab) continue;
        BSTR name = nullptr;
        tab->get_CurrentName(&name);
        IUnknown* unknown = nullptr;
        IUIAutomationSelectionItemPattern* selection = nullptr;
        BOOL selected = FALSE;
        const bool is_selected_document =
            name && matches_document(std::wstring_view(name, SysStringLen(name))) &&
            SUCCEEDED(tab->GetCurrentPattern(UIA_SelectionItemPatternId, &unknown)) && unknown &&
            SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&selection))) && selection &&
            SUCCEEDED(selection->get_CurrentIsSelected(&selected)) && selected;
        if (name) SysFreeString(name);
        SafeRelease(selection);
        SafeRelease(unknown);
        SafeRelease(tab);
        if (is_selected_document) {
          SafeRelease(tabs);
          SafeRelease(condition);
          SafeRelease(root);
          return true;
        }
      }
    }
    SafeRelease(tabs);
    SafeRelease(condition);
    SafeRelease(root);
  }

  const int title_length = GetWindowTextLengthW(window);
  if (title_length <= 0) return false;
  std::vector<wchar_t> title(static_cast<size_t>(title_length) + 1);
  if (GetWindowTextW(window, title.data(), static_cast<int>(title.size())) <= 0) return false;
  return matches_document(title.data());
}

std::vector<TargetWindowObservation> ObserveTargetWindows(
    const TargetConfig& target, const std::set<HWND>& existing, DWORD launched_process_id,
    IUIAutomation* automation, const std::filesystem::path& temporary_document,
    bool inspect_reused_document) {
  struct Data {
    const TargetConfig* target;
    const std::set<HWND>* existing;
    DWORD launched_process_id;
    IUIAutomation* automation;
    const std::filesystem::path* temporary_document;
    bool inspect_reused_document;
    std::vector<TargetWindowObservation>* observations;
  } data{&target,    &existing,           launched_process_id,
         automation, &temporary_document, inspect_reused_document,
         nullptr};
  std::vector<TargetWindowObservation> observations;
  data.observations = &observations;
  EnumWindows(
      [](HWND window, LPARAM param) -> BOOL {
        auto* data = reinterpret_cast<Data*>(param);
        if (!IsConfiguredWindow(window, *data->target)) return TRUE;
        DWORD process_id = 0;
        GetWindowThreadProcessId(window, &process_id);
        const bool existed_before = data->existing->contains(window);
        const bool inspect_existing = existed_before && data->inspect_reused_document;
        const bool executable_matches =
            !existed_before || inspect_existing
                ? TargetExecutableMatches(window, *data->target, data->launched_process_id)
                : false;
        data->observations->push_back(
            {.window_id = reinterpret_cast<std::uintptr_t>(window),
             .process_id = process_id,
             .existed_before = existed_before,
             .executable_matches = executable_matches,
             .temporary_document_selected =
                 inspect_existing && executable_matches &&
                 data->target->allow_reused_window_for_temporary_document &&
                 TemporaryDocumentIsSelected(data->automation, window, *data->temporary_document),
             .title_matches = TargetTitleMatches(window, *data->target)});
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&data));
  return observations;
}

bool FindUniqueVisibleDescendant(IUIAutomationElement* root, IUIAutomationCondition* condition,
                                 IUIAutomationElement** result) {
  if (!result) return false;
  *result = nullptr;
  IUIAutomationElementArray* matches = nullptr;
  if (FAILED(root->FindAll(TreeScope_Descendants, condition, &matches)) || !matches) return false;
  int length = 0;
  matches->get_Length(&length);
  IUIAutomationElement* visible = nullptr;
  for (int index = 0; index < length; ++index) {
    IUIAutomationElement* element = nullptr;
    if (FAILED(matches->GetElement(index, &element)) || !element) continue;
    BOOL offscreen = TRUE;
    if (SUCCEEDED(element->get_CurrentIsOffscreen(&offscreen)) && !offscreen) {
      if (visible) {
        SafeRelease(element);
        SafeRelease(visible);
        SafeRelease(matches);
        return false;
      }
      visible = element;
      continue;
    }
    SafeRelease(element);
  }
  SafeRelease(matches);
  *result = visible;
  return visible != nullptr;
}

std::wstring QuoteArgument(std::wstring_view value) {
  std::wstring result = L"\"";
  for (const wchar_t ch : value) {
    if (ch == L'"') result += L'\\';
    result += ch;
  }
  result += L'"';
  return result;
}

std::wstring TrimTrailingLineBreaks(std::wstring value) {
  while (!value.empty() && (value.back() == L'\r' || value.back() == L'\n')) value.pop_back();
  return value;
}

std::optional<std::wstring> ReadValuePatternText(IUIAutomationElement* element) {
  IUnknown* unknown = nullptr;
  if (FAILED(element->GetCurrentPattern(UIA_ValuePatternId, &unknown)) || !unknown) {
    return std::nullopt;
  }
  std::optional<std::wstring> result;
  IUIAutomationValuePattern* value_pattern = nullptr;
  if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&value_pattern))) && value_pattern) {
    BSTR value = nullptr;
    const HRESULT hr = value_pattern->get_CurrentValue(&value);
    if (SUCCEEDED(hr)) {
      result =
          TrimTrailingLineBreaks(value ? std::wstring(value, SysStringLen(value)) : std::wstring{});
    }
    if (value) SysFreeString(value);
    SafeRelease(value_pattern);
  }
  SafeRelease(unknown);
  return result;
}

std::optional<std::wstring> ReadTextPatternText(IUIAutomationElement* element) {
  IUnknown* unknown = nullptr;
  if (FAILED(element->GetCurrentPattern(UIA_TextPatternId, &unknown)) || !unknown) {
    return std::nullopt;
  }
  std::optional<std::wstring> result;
  IUIAutomationTextPattern* text_pattern = nullptr;
  if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&text_pattern))) && text_pattern) {
    IUIAutomationTextRange* range = nullptr;
    BSTR value = nullptr;
    HRESULT hr = text_pattern->get_DocumentRange(&range);
    if (SUCCEEDED(hr) && range) hr = range->GetText(-1, &value);
    if (SUCCEEDED(hr)) {
      result =
          TrimTrailingLineBreaks(value ? std::wstring(value, SysStringLen(value)) : std::wstring{});
    }
    if (value) SysFreeString(value);
    SafeRelease(range);
    SafeRelease(text_pattern);
  }
  SafeRelease(unknown);
  return result;
}

// 取得元の選び方は SelectReadText（Auto は従来どおり、ValueOnly は Value の空を空として扱う）。
ObservedRead ReadElementText(IUIAutomationElement* element, ReadSourcePolicy policy) {
  return SelectReadText(policy, ReadValuePatternText(element),
                        [&] { return ReadTextPatternText(element); });
}

std::filesystem::path FailureDirectory(const std::filesystem::path& output,
                                       const CaseResult& result) {
  return output / "failures" /
         (result.id + "_" + (result.status == ResultStatus::Fail ? "fail" : "failing-skip"));
}

}  // namespace

AutomationSession::AutomationSession(TargetConfig target) : target_(std::move(target)) {}

AutomationSession::~AutomationSession() {
  CloseLaunchedWindow();
  SafeRelease(editor_);
  SafeRelease(automation_);
  if (process_info_.hThread) CloseHandle(process_info_.hThread);
  if (process_info_.hProcess) CloseHandle(process_info_.hProcess);
  if (remove_temporary_document_on_destroy_ && !temporary_document_.empty()) {
    std::error_code ec;
    std::filesystem::remove(temporary_document_, ec);
  }
}

bool AutomationSession::Start(std::string* reason_code) {
  const auto existing = SnapshotTargetWindows(target_);
  const auto executable = ResolveExecutable(target_.executable);
  std::cout << "Executable resolution (" << target_.id
            << "): " << ExecutableResolutionSourceName(executable.source) << "\n";
  std::wstring command = QuoteArgument(executable.path.wstring());
  for (const auto& argument : target_.arguments) command += L" " + QuoteArgument(argument);
  if (target_.use_temporary_document) {
    temporary_document_ = CreateTemporaryDocument(target_);
    if (temporary_document_.empty()) {
      if (reason_code) *reason_code = "temporary-document-create-failed";
      return false;
    }
    command += L" " + QuoteArgument(temporary_document_.wstring());
  }
  std::vector<wchar_t> writable(command.begin(), command.end());
  writable.push_back(L'\0');

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  if (!CreateProcessW(nullptr, writable.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                      &startup, &process_info_)) {
    if (reason_code) *reason_code = "target-launch-failed";
    return false;
  }
  owns_launched_process_ = true;
  if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&automation_)))) {
    if (reason_code) *reason_code = "uia-initialization-failed";
    return false;
  }
  WaitForInputIdle(process_info_.hProcess, 5000);
  TargetSurfaceSelection selection;
  for (int attempt = 0; attempt < 100 && !window_; ++attempt) {
    const bool inspect_reused_document = target_.allow_reused_window_for_temporary_document &&
                                         attempt >= 10 &&
                                         ((attempt - 10) % 5 == 0 || attempt == 99);
    const auto observations =
        ObserveTargetWindows(target_, existing, process_info_.dwProcessId, automation_,
                             temporary_document_, inspect_reused_document);
    selection = SelectTargetSurface(observations, process_info_.dwProcessId,
                                    target_.allow_reused_window_for_temporary_document);
    if (selection.ownership != TargetSurfaceOwnership::None) {
      window_ = reinterpret_cast<HWND>(selection.window_id);
      owns_window_ = selection.ownership == TargetSurfaceOwnership::Window;
      owns_document_tab_ = selection.ownership == TargetSurfaceOwnership::DocumentTab;
      window_process_is_launched_process_ = selection.window_process_is_launched_process;
    }
    if (!window_) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (!window_) {
    if (selection.failure == TargetSurfaceFailure::DocumentOwnershipNotEstablished &&
        !temporary_document_.empty()) {
      remove_temporary_document_on_destroy_ = false;
      std::wcerr << L"Preserved temporary document because target ownership was not established: "
                 << temporary_document_.wstring() << L"\n";
    }
    if (reason_code) *reason_code = TargetSurfaceFailureReason(selection.failure);
    return false;
  }
  constexpr auto kEditorDiscoveryTimeout = std::chrono::seconds(15);
  const auto editor_discovery_started = std::chrono::steady_clock::now();
  const auto editor_discovery_deadline = editor_discovery_started + kEditorDiscoveryTimeout;
  do {
    if (FindEditorElement()) break;
    if (std::chrono::steady_clock::now() >= editor_discovery_deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  } while (!editor_);
  editor_discovery_duration_ms_ =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - editor_discovery_started)
                                .count());
  if (!editor_) {
    if (reason_code) *reason_code = "editor-element-not-found";
    return false;
  }
  if (!FocusEditor()) {
    if (reason_code) *reason_code = "editor-focus-failed";
    return false;
  }
  return true;
}

bool AutomationSession::FindEditorElement() {
  IUIAutomationElement* root = nullptr;
  if (FAILED(automation_->ElementFromHandle(window_, &root)) || !root) return false;
  const std::array<CONTROLTYPEID, 2> control_types =
      target_.editor_control_type == "edit"
          ? std::array<CONTROLTYPEID, 2>{UIA_EditControlTypeId, UIA_DocumentControlTypeId}
          : std::array<CONTROLTYPEID, 2>{UIA_DocumentControlTypeId, UIA_EditControlTypeId};
  for (const CONTROLTYPEID control_type : control_types) {
    VARIANT type_value;
    VariantInit(&type_value);
    type_value.vt = VT_I4;
    type_value.lVal = control_type;
    IUIAutomationCondition* type_condition = nullptr;
    if (FAILED(automation_->CreatePropertyCondition(UIA_ControlTypePropertyId, type_value,
                                                    &type_condition)) ||
        !type_condition) {
      continue;
    }

    IUIAutomationCondition* name_condition = nullptr;
    IUIAutomationCondition* combined_condition = nullptr;
    IUIAutomationCondition* search_condition = type_condition;
    if (!target_.editor_name.empty()) {
      VARIANT name_value;
      VariantInit(&name_value);
      name_value.vt = VT_BSTR;
      name_value.bstrVal = SysAllocString(target_.editor_name.c_str());
      const bool name_created = name_value.bstrVal &&
                                SUCCEEDED(automation_->CreatePropertyCondition(
                                    UIA_NamePropertyId, name_value, &name_condition)) &&
                                name_condition;
      VariantClear(&name_value);
      if (!name_created ||
          FAILED(automation_->CreateAndCondition(type_condition, name_condition,
                                                 &combined_condition)) ||
          !combined_condition) {
        SafeRelease(name_condition);
        SafeRelease(type_condition);
        continue;
      }
      search_condition = combined_condition;
    }

    if (owns_document_tab_) {
      FindUniqueVisibleDescendant(root, search_condition, &editor_);
    } else {
      root->FindFirst(TreeScope_Descendants, search_condition, &editor_);
    }
    SafeRelease(combined_condition);
    SafeRelease(name_condition);
    SafeRelease(type_condition);
    if (editor_) break;
  }
  if (!editor_ && target_.editor_name.empty() && !target_.edit_control_class.empty()) {
    VARIANT value;
    VariantInit(&value);
    value.vt = VT_BSTR;
    value.bstrVal = SysAllocString(target_.edit_control_class.c_str());
    IUIAutomationCondition* condition = nullptr;
    if (value.bstrVal &&
        SUCCEEDED(
            automation_->CreatePropertyCondition(UIA_ClassNamePropertyId, value, &condition)) &&
        condition) {
      if (owns_document_tab_) {
        FindUniqueVisibleDescendant(root, condition, &editor_);
      } else {
        root->FindFirst(TreeScope_Descendants, condition, &editor_);
      }
      SafeRelease(condition);
    }
    VariantClear(&value);
  }
  SafeRelease(root);
  return editor_ != nullptr;
}

bool AutomationSession::FocusEditor() {
  if (!window_ || !editor_) {
    focus_lost_ = true;
    return false;
  }
  if (owns_document_tab_ &&
      !TemporaryDocumentIsSelected(automation_, window_, temporary_document_)) {
    focus_lost_ = true;
    return false;
  }
  ShowWindow(window_, SW_RESTORE);
  SetForegroundWindow(window_);
  if (!target_.refocus_with_tab) editor_->SetFocus();
  for (int attempt = 0; attempt < 20; ++attempt) {
    if (IsTargetForeground() &&
        (!owns_document_tab_ ||
         TemporaryDocumentIsSelected(automation_, window_, temporary_document_))) {
      if (target_.refocus_with_tab && !RefocusEditorWithTab()) break;
      focus_lost_ = false;
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  focus_lost_ = true;
  return false;
}

bool AutomationSession::IsTargetForeground() const {
  if (!window_ || !IsWindow(window_)) return false;
  // Another tab coming to the front keeps the window but changes its title. Keys
  // would go to that tab, so a required title is checked again before every input.
  if (!TargetTitleMatches(window_, target_)) return false;
  const HWND foreground = GetForegroundWindow();
  return foreground == window_ || (foreground && IsChild(window_, foreground));
}

bool AutomationSession::IsScenarioEditorActive() const {
  if (!IsTargetForeground() ||
      (owns_document_tab_ &&
       !TemporaryDocumentIsSelected(automation_, window_, temporary_document_))) {
    return false;
  }
  return EditorHasKeyboardFocus().value_or(false);
}

std::optional<bool> AutomationSession::EditorHasKeyboardFocus() const {
  IUIAutomationElement* focused = nullptr;
  if (FAILED(automation_->GetFocusedElement(&focused)) || !focused) return std::nullopt;
  IUIAutomationTreeWalker* walker = nullptr;
  automation_->get_RawViewWalker(&walker);
  bool matches = false;
  for (unsigned depth = 0; focused && depth < 32; ++depth) {
    BOOL same = FALSE;
    if (SUCCEEDED(automation_->CompareElements(editor_, focused, &same)) && same) {
      matches = true;
      break;
    }
    IUIAutomationElement* parent = nullptr;
    if (walker) walker->GetParentElement(focused, &parent);
    SafeRelease(focused);
    focused = parent;
  }
  SafeRelease(focused);
  SafeRelease(walker);
  return matches;
}

bool AutomationSession::RefocusEditorWithTab() {
  const EditorFocusActions actions{
      [this] { return EditorHasKeyboardFocus(); },
      [this] { editor_->SetFocus(); },
      [this] { return SendVirtualKey(VK_TAB); },
      [this] { return SendModifiedKey({VK_SHIFT}, VK_TAB); },
      [] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); },
  };
  const RefocusOutcome outcome = RefocusEditor(actions, editor_refocused_);
  editor_refocused_ = IsRefocused(outcome);
  if (outcome == RefocusOutcome::Refocused) {
    std::cout << "Editor refocused with Tab and Shift+Tab (" << target_.id << ")\n";
  } else if (!editor_refocused_) {
    std::cerr << "Editor refocus failed (" << target_.id << "): " << RefocusOutcomeText(outcome)
              << "\n";
  }
  return editor_refocused_;
}

bool AutomationSession::SendKeyInputs(const std::vector<INPUT>& inputs) {
  if (inputs.empty()) return true;
  if (!IsTargetForeground()) {
    focus_lost_ = true;
    return false;
  }
  const bool sent = SendInput(static_cast<UINT>(inputs.size()), const_cast<INPUT*>(inputs.data()),
                              sizeof(INPUT)) == inputs.size();
  last_input_at_ = std::chrono::steady_clock::now();
  return sent;
}

void AutomationSession::NoteInputAction(std::string action) {
  last_input_action_ = std::move(action);
}

uint64_t AutomationSession::MillisecondsSinceInput() const {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - last_input_at_)
                                   .count());
}

bool AutomationSession::SendVirtualKey(WORD virtual_key) {
  INPUT down{};
  down.type = INPUT_KEYBOARD;
  down.ki.wVk = virtual_key;
  INPUT up = down;
  up.ki.dwFlags = KEYEVENTF_KEYUP;
  const bool sent = SendKeyInputs({down, up});
  NoteInputAction(VirtualKeyAction(virtual_key, false));
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  return sent;
}

bool AutomationSession::SendAscii(const std::string& text) {
  if (!FocusEditor()) return false;
  for (const unsigned char ch : text) {
    WORD key = 0;
    if (ch >= 'a' && ch <= 'z') {
      key = static_cast<WORD>('A' + (ch - 'a'));
    } else if (ch >= 'A' && ch <= 'Z') {
      key = static_cast<WORD>(ch);
    } else {
      return false;
    }
    if (!SendVirtualKey(key)) return false;
    typed_ascii_ += static_cast<char>(ch);
  }
  NoteInputAction(AsciiInputAction(text.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  return true;
}

bool AutomationSession::SendUnicode(std::wstring_view text) {
  if (!FocusEditor()) return false;
  std::vector<INPUT> inputs;
  inputs.reserve(text.size() * 2);
  for (const wchar_t code_unit : text) {
    INPUT down{};
    down.type = INPUT_KEYBOARD;
    down.ki.wScan = code_unit;
    down.ki.dwFlags = KEYEVENTF_UNICODE;
    INPUT up = down;
    up.ki.dwFlags |= KEYEVENTF_KEYUP;
    inputs.push_back(down);
    inputs.push_back(up);
  }
  if (!SendKeyInputs(inputs)) return false;
  NoteInputAction(UnicodeInputAction(text.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  return true;
}

bool AutomationSession::SendModifiedKey(std::initializer_list<WORD> modifiers, WORD virtual_key) {
  return SendKeyChord(std::span<const WORD>(modifiers.begin(), modifiers.size()), virtual_key);
}

bool AutomationSession::SendKeyChord(std::span<const WORD> modifiers, WORD virtual_key) {
  std::vector<INPUT> inputs;
  inputs.reserve(modifiers.size() * 2 + 2);
  for (const WORD modifier : modifiers) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = modifier;
    inputs.push_back(input);
  }
  INPUT key_down{};
  key_down.type = INPUT_KEYBOARD;
  key_down.ki.wVk = virtual_key;
  inputs.push_back(key_down);
  INPUT key_up = key_down;
  key_up.ki.dwFlags = KEYEVENTF_KEYUP;
  inputs.push_back(key_up);
  for (auto it = modifiers.end(); it != modifiers.begin();) {
    --it;
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = *it;
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    inputs.push_back(input);
  }
  const bool sent = SendKeyInputs(inputs);
  NoteInputAction(VirtualKeyAction(virtual_key, true));
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  return sent;
}

CaseResult AutomationSession::RunScenario(const ScenarioOptions& options, ScenarioReport& report) {
  CaseResult result;
  result.id = kScenarioId;
  if (!IsScenarioEditorActive()) {
    result.reason_code = "focus-lost";
    return result;
  }
  if (!ClearEditor()) {
    result.reason_code = input_failure_reason();
    return result;
  }
  DWORD target_pid = 0;
  GetWindowThreadProcessId(window_, &target_pid);
  ScenarioTipLog log;
  for (const auto& key : options.keys) {
    if (!IsScenarioEditorActive()) {
      result.reason_code = "focus-lost";
      break;
    }
    const bool sent = key.modifiers.empty() ? SendVirtualKey(key.virtual_key)
                                            : SendKeyChord(key.modifiers, key.virtual_key);
    if (!sent) {
      result.reason_code = input_failure_reason();
      break;
    }
  }
  if (result.reason_code.empty()) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    std::optional<std::wstring> actual;
    unsigned consecutive_matches = 0;
    do {
      if (!IsScenarioEditorActive()) {
        result.reason_code = "focus-lost";
        actual.reset();
        break;
      }
      actual = ReadElementText(editor_, target_.read_source_policy).text;
      if (actual && *actual == options.expected) {
        if (++consecutive_matches == 3) break;
      } else {
        consecutive_matches = 0;
      }
      std::this_thread::sleep_until((std::min)(deadline, std::chrono::steady_clock::now() + 50ms));
    } while (std::chrono::steady_clock::now() < deadline);
    if (result.reason_code.empty() && !IsScenarioEditorActive()) {
      result.reason_code = "focus-lost";
      actual.reset();
    }
    const bool matched =
        EvaluateScenario(actual ? std::optional<std::wstring_view>(*actual) : std::nullopt,
                         options.expected, report);
    if (result.reason_code.empty()) {
      if (!actual) {
        result.reason_code = "text-pattern-unavailable";
      } else if (matched && consecutive_matches == 3) {
        result.status = ResultStatus::Pass;
        result.reason_code = "expected-commit-observed";
      } else {
        result.status = ResultStatus::Fail;
        result.reason_code = "expected-commit-not-observed";
      }
    }
  }
  report.tip_events = log.Events(target_pid);
  return result;
}

bool AutomationSession::DismissPredictionWindow() {
  prediction_window_remained_ = false;
  if (!PredictionRect()) return true;
  if (!SendVirtualKey(VK_ESCAPE)) return false;
  for (int attempt = 0; attempt < 20 && PredictionRect(); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  prediction_window_remained_ = PredictionRect().has_value();
  return !prediction_window_remained_;
}

bool AutomationSession::ClearEditor() {
  typed_ascii_.clear();
  if (!FocusEditor() || !DismissPredictionWindow()) return false;
  if (!SendVirtualKey(VK_ESCAPE)) return false;
  const ClearStrategy strategy = SelectClearStrategy(target_);
  if (strategy == ClearStrategy::EscapeOnly) return true;
  // clear_with_keyboard のターゲットは UIA の SetValue を使わない。Edge（Chromium）では
  // SetValue の後に composition が文書の外（画面左上の別窓）へ出て、以降の打鍵の判定が狂う。
  IUnknown* unknown = nullptr;
  if (strategy == ClearStrategy::ValueThenKeyboard &&
      SUCCEEDED(editor_->GetCurrentPattern(UIA_ValuePatternId, &unknown)) && unknown) {
    IUIAutomationValuePattern* value_pattern = nullptr;
    if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&value_pattern))) && value_pattern) {
      BSTR empty = SysAllocString(L"");
      const HRESULT hr = empty ? value_pattern->SetValue(empty) : E_OUTOFMEMORY;
      if (empty) SysFreeString(empty);
      SafeRelease(value_pattern);
      SafeRelease(unknown);
      if (SUCCEEDED(hr)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        return true;
      }
    }
    SafeRelease(unknown);
  }
  INPUT control_down{};
  control_down.type = INPUT_KEYBOARD;
  control_down.ki.wVk = VK_CONTROL;
  INPUT a_down{};
  a_down.type = INPUT_KEYBOARD;
  a_down.ki.wVk = 'A';
  INPUT a_up = a_down;
  a_up.ki.dwFlags = KEYEVENTF_KEYUP;
  INPUT control_up = control_down;
  control_up.ki.dwFlags = KEYEVENTF_KEYUP;
  if (!SendKeyInputs({control_down, a_down, a_up, control_up})) return false;
  return SendVirtualKey(VK_DELETE);
}

std::optional<std::wstring> AutomationSession::ReadEditorText() {
  if (!editor_) return std::nullopt;
  if (!settle_reads_) {
    auto read = ReadElementText(editor_, target_.read_source_policy);
    read_trace_.RecordRead(ReadPhase::Judge, last_input_action_, MillisecondsSinceInput(), read,
                           typed_ascii_);
    return std::move(read.text);
  }
  const auto started_at = std::chrono::steady_clock::now();
  const auto outcome = SettleReads(
      SettleOptions{}, [&] { return ReadElementText(editor_, target_.read_source_policy); },
      [&] {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - started_at)
                                         .count());
      },
      [](uint64_t milliseconds) {
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
      },
      [&](const ObservedRead& read) {
        read_trace_.RecordRead(ReadPhase::Settle, last_input_action_, MillisecondsSinceInput(),
                               read, typed_ascii_);
      });
  read_trace_.RecordSettleSummary(outcome.stable, outcome.reads, MillisecondsSinceInput());
  return outcome.last.text;
}

void AutomationSession::BeginCase() {
  read_trace_.Clear();
  last_input_action_.clear();
}

void AutomationSession::AppendPostFailureReads(const std::filesystem::path& failure_log) {
  if (!editor_ || read_trace_.empty()) return;
  const size_t recorded_before = read_trace_.size();
  // 失敗の判定後に値が変わるか（古い値を読んでいたか）を見る。判定結果は変えない。
  constexpr std::array<int, 4> kDelaysMs = {0, 250, 250, 500};
  for (const int delay_ms : kDelaysMs) {
    if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    const auto elapsed = MillisecondsSinceInput();
    read_trace_.RecordRead(ReadPhase::PostFailure, last_input_action_, elapsed,
                           {ReadValuePatternText(editor_), ReadSource::Value}, typed_ascii_);
    read_trace_.RecordRead(ReadPhase::PostFailure, last_input_action_, elapsed,
                           {ReadTextPatternText(editor_), ReadSource::Text}, typed_ascii_);
  }
  // 矩形と画像の採取（CaptureFailureArtifacts）より後に、追加分だけを failure.log へ足す。
  std::ofstream log(failure_log, std::ios::binary | std::ios::app);
  const auto lines = read_trace_.Lines();
  for (size_t i = recorded_before; i < lines.size(); ++i) log << lines[i] << "\n";
}

std::optional<RECT> AutomationSession::CaretRect() const {
  if (!window_) return std::nullopt;
  const DWORD thread_id = GetWindowThreadProcessId(window_, nullptr);
  GUITHREADINFO info{};
  info.cbSize = sizeof(info);
  if (!GetGUIThreadInfo(thread_id, &info) || !info.hwndCaret) return std::nullopt;
  RECT rect = info.rcCaret;
  MapWindowPoints(info.hwndCaret, nullptr, reinterpret_cast<POINT*>(&rect), 2);
  return rect;
}

std::optional<RECT> AutomationSession::CandidateRect() const {
  return WindowRectForClass(target_.candidate_window_class, /*predictions=*/false);
}

std::optional<RECT> AutomationSession::PredictionRect() const {
  return WindowRectForClass(target_.candidate_window_class, /*predictions=*/true);
}

std::optional<RECT> AutomationSession::WindowRectForClass(std::wstring_view class_name,
                                                          bool predictions) const {
  if (!window_) return std::nullopt;
  DWORD target_process_id = 0;
  GetWindowThreadProcessId(window_, &target_process_id);
  struct Data {
    std::wstring_view class_name;
    DWORD process_id;
    bool predictions;
    HWND result{nullptr};
  } data{class_name, target_process_id, predictions};
  EnumWindows(
      [](HWND window, LPARAM param) -> BOOL {
        auto* data = reinterpret_cast<Data*>(param);
        DWORD process_id = 0;
        GetWindowThreadProcessId(window, &process_id);
        if (process_id != data->process_id || !IsWindowVisible(window)) return TRUE;
        wchar_t class_name[256]{};
        GetClassNameW(window, class_name, static_cast<int>(std::size(class_name)));
        const bool showing_predictions =
            reinterpret_cast<UINT_PTR>(GetPropW(window, kCandidateWindowModeProperty)) ==
            kCandidateWindowModePrediction;
        if (data->class_name == class_name && showing_predictions == data->predictions) {
          data->result = window;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&data));
  if (!data.result) return std::nullopt;
  RECT rect{};
  return GetWindowRect(data.result, &rect) ? std::optional<RECT>(rect) : std::nullopt;
}

bool AutomationSession::CaptureFailureArtifacts(
    const CaseResult& result, const std::filesystem::path& output_directory) const {
  if (result.failure_directory.empty()) return false;
  std::error_code ec;
  std::filesystem::create_directories(result.failure_directory, ec);
  if (ec) return false;

  std::ofstream log(result.failure_directory / "failure.log", std::ios::binary | std::ios::trunc);
  log << "case=" << result.id << "\n"
      << "status=" << ResultStatusName(result.status) << "\n"
      << "reason_code=" << result.reason_code << "\n"
      << "editor_discovery_duration_ms=" << editor_discovery_duration_ms_ << "\n";
  if (settle_reads_) log << "settle_reads=on\n";
  // 読み取りの記録は長さ・文字種の個数・列挙ラベルだけで、観測した本文は書かない。
  for (const auto& line : read_trace_.Lines()) log << line << "\n";
  if (!log.good()) return false;
  if (!window_) return true;

  std::vector<RECT> highlight_rects;
  RECT target_rect{};
  if (GetWindowRect(window_, &target_rect)) {
    highlight_rects.push_back(target_rect);
    log << "target_rect=" << target_rect.left << "," << target_rect.top << "," << target_rect.right
        << "," << target_rect.bottom << "\n";
  }
  if (const auto candidate = CandidateRect()) {
    highlight_rects.push_back(*candidate);
    log << "candidate_rect=" << candidate->left << "," << candidate->top << "," << candidate->right
        << "," << candidate->bottom << "\n";
  }
  log.flush();
  const auto screenshot = result.failure_directory / "screenshot.png";
  const bool captured = WriteGeometryOverlayPng(screenshot, highlight_rects);
  if (captured) {
    std::error_code copy_ec;
    std::filesystem::copy_file(
        screenshot,
        output_directory / "screenshots" /
            (target_.id + "_" + result.id + "_" + ResultStatusName(result.status) + ".png"),
        std::filesystem::copy_options::overwrite_existing, copy_ec);
  }
  return captured;
}

void AutomationSession::CloseLaunchedWindow() {
  auto close_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(target_.close_grace_period_ms);
  const bool has_owned_surface =
      window_ && IsWindow(window_) && (owns_window_ || owns_document_tab_);
  const bool reused_document_is_selected =
      owns_document_tab_ && has_owned_surface &&
      TemporaryDocumentIsSelected(automation_, window_, temporary_document_);
  const bool may_cleanup_surface = owns_window_ || reused_document_is_selected;
  bool surface_cleanup_succeeded = !has_owned_surface;
  bool temporary_document_saved = false;
  if (temporary_document_.empty() || !target_.save_temporary_document_before_close) {
    temporary_document_saved = true;
  }
  if (has_owned_surface && may_cleanup_surface) {
    if (!temporary_document_.empty() && target_.save_temporary_document_before_close && editor_) {
      std::error_code write_time_error;
      const auto previous_write_time =
          std::filesystem::last_write_time(temporary_document_, write_time_error);
      const bool save_requested =
          !write_time_error && ClearEditor() && SendModifiedKey({VK_CONTROL}, 'S');
      while (save_requested && std::chrono::steady_clock::now() < close_deadline) {
        std::error_code current_write_error;
        const auto current_write_time =
            std::filesystem::last_write_time(temporary_document_, current_write_error);
        std::error_code size_error;
        const auto current_size = std::filesystem::file_size(temporary_document_, size_error);
        if (!current_write_error && !size_error && current_write_time != previous_write_time &&
            current_size == 0) {
          temporary_document_saved = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    }

    close_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(target_.close_grace_period_ms);
    // Closing a window whose required title is gone would close someone else's tab.
    if (owns_window_ && temporary_document_saved && TargetTitleMatches(window_, target_)) {
      PostMessageW(window_, WM_CLOSE, 0, 0);
      while (IsWindow(window_) && std::chrono::steady_clock::now() < close_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      surface_cleanup_succeeded = !IsWindow(window_);
    } else if (owns_document_tab_ && temporary_document_saved) {
      if (!TemporaryDocumentIsSelected(automation_, window_, temporary_document_)) {
        std::wcerr << L"Skipped temporary tab close because the owned document is no longer "
                      L"selected: "
                   << temporary_document_.wstring() << L"\n";
      } else if (!FocusEditor()) {
        std::wcerr << L"Skipped temporary tab close because editor focus could not be confirmed: "
                   << temporary_document_.wstring() << L"\n";
      } else if (!SendModifiedKey({VK_CONTROL}, 'W')) {
        std::wcerr << L"Temporary tab close input failed: " << temporary_document_.wstring()
                   << L"\n";
      } else {
        while (IsWindow(window_) &&
               TemporaryDocumentIsSelected(automation_, window_, temporary_document_) &&
               std::chrono::steady_clock::now() < close_deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        surface_cleanup_succeeded =
            !IsWindow(window_) ||
            !TemporaryDocumentIsSelected(automation_, window_, temporary_document_);
      }
    }
  }
  if (has_owned_surface && !surface_cleanup_succeeded) {
    if (!temporary_document_.empty()) {
      remove_temporary_document_on_destroy_ = false;
      std::wcerr << L"Preserved temporary document because target cleanup was not confirmed: "
                 << temporary_document_.wstring() << L"\n";
    } else {
      std::cerr << "Target window cleanup was not confirmed\n";
    }
  }
  const bool may_terminate_launched_process =
      !owns_window_ || !window_process_is_launched_process_ || surface_cleanup_succeeded;
  if (owns_launched_process_ && process_info_.hProcess && may_terminate_launched_process) {
    const auto now = std::chrono::steady_clock::now();
    const DWORD remaining_ms =
        now < close_deadline
            ? static_cast<DWORD>(
                  std::chrono::duration_cast<std::chrono::milliseconds>(close_deadline - now)
                      .count())
            : 0;
    if (WaitForSingleObject(process_info_.hProcess, remaining_ms) == WAIT_TIMEOUT) {
      TerminateProcess(process_info_.hProcess, 0);
      WaitForSingleObject(process_info_.hProcess, 1000);
    }
  } else if (owns_launched_process_ && process_info_.hProcess) {
    std::cerr << "Skipped launched process termination because its window cleanup was not "
                 "confirmed\n";
  }
  window_ = nullptr;
  owns_window_ = false;
  owns_document_tab_ = false;
  owns_launched_process_ = false;
  window_process_is_launched_process_ = false;
}

}  // namespace azookey::compat_test

namespace {

void PrintUsage() {
  std::cout << "compat_test [--target <target.json>] [--output <directory>]\n"
               "            [--cases <C-NNN,...>] [--skip <C-NNN,...>]\n"
               "            [--settle-reads]\n"
               "compat_test --scenario \"<keys>\" --expect \"<text>\"\n"
               "            [--target <target.json>] [--output <directory>]\n";
}

std::set<std::string> BaselineDependents(
    const std::map<std::string, azookey::compat_test::CaseDefinition>& registered) {
  std::set<std::string> dependents;
  for (const auto& [id, definition] : registered) {
    if (definition.requires_baseline) dependents.insert(id);
  }
  return dependents;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  using namespace azookey::compat_test;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (!AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                    DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
    std::cerr << "Per-monitor v2 DPI awareness is required\n";
    return 70;
  }
  std::string argument_error;
  const std::vector<std::wstring_view> arguments(argv + 1, argv + argc);
  const auto options = ParseRunnerOptions(arguments, argument_error);
  if (!options) {
    if (argument_error.empty()) {
      PrintUsage();
    } else {
      std::cerr << argument_error << "\n";
    }
    return 64;
  }
  if (options->help) {
    PrintUsage();
    return 0;
  }

  const auto& scenario = options->scenario;
  const auto target_path = options->target_path.value_or(AZOOKEY_COMPAT_DEFAULT_TARGET);
  auto output_path = options->output_path;
  const auto target = LoadTargetConfig(target_path);
  if (!target || (scenario && !target->use_temporary_document)) {
    std::cerr << "Invalid target configuration\n";
    return 64;
  }

  std::map<std::string, CaseDefinition> registered;
  for (const auto& definition : {
           MakeC001BasicInputCase(),
           MakeC002BackspaceCase(),
           MakeC003EscapeCase(),
           MakeC004CandidatePositionCase(),
           MakeC005MonitorClampCase(),
           MakeC006DpiScalingCase(),
           MakeC007SurrogatePairCase(),
           MakeC008UndoRedoCase(),
           MakeC009FocusTransitionCase(),
           MakeC010HostRecoveryCase(),
           MakeC011ShortcutRoutingCase(),
           MakeC012RomanizationCase(),
           MakeC013HostHangCase(),
           MakeC014ExtraRomajiCase(),
           MakeC015CandidateKeysCase(),
           MakeC016FastInputCase(),
           MakeC017ControlBackspaceCase(),
           MakeC018LiveConversionCase(),
           MakeC019PredictionWindowCase(),
       }) {
    registered.emplace(definition.id, definition);
  }
  const auto baseline_dependents = BaselineDependents(registered);

  std::string selection_error;
  std::optional<CasePlan> plan;
  if (scenario) {
    plan.emplace();
    plan->executed = {kScenarioId};
    plan->excluded = target->cases;
  } else {
    plan = PlanCaseSelection(target->cases, options->requested_cases,
                             options->skipped_cases.value_or(std::vector<std::string>{}),
                             baseline_dependents, &selection_error);
  }
  if (!plan) {
    std::cerr << "Invalid case selection: " << selection_error << "\n";
    return 64;
  }
  if (!plan->excluded.empty()) {
    std::cout << "Excluded cases: ";
    for (const auto& id : plan->excluded) std::cout << id << " ";
    std::cout << "\n";
  }
  if (!plan->prerequisites_added.empty()) {
    std::cout << "Added prerequisite case " << kBaselineCaseId << "\n";
  }

  if (output_path.empty()) output_path = CreateTimestampedOutputDirectory();
  if (!PrepareOutputDirectory(output_path)) {
    std::cerr << "Unable to create output directory\n";
    return 70;
  }

  const HRESULT com_result = OleInitialize(nullptr);
  if (FAILED(com_result)) {
    std::cerr << "COM initialization failed\n";
    return 70;
  }

  std::vector<CaseResult> results;
  ScenarioReport scenario_report;
  if (scenario) EvaluateScenario(std::nullopt, scenario->expected, scenario_report);
  {
    AutomationSession session(*target);
    session.set_settle_reads(options->settle_reads);
    std::string start_reason;
    const bool started = session.Start(&start_reason);
    for (const auto& case_id : plan->executed) {
      CaseResult result;
      result.id = case_id;
      const auto started_at = std::chrono::steady_clock::now();
      session.BeginCase();
      if (!started) {
        result.status = ResultStatus::FailingSkip;
        result.reason_code = start_reason;
      } else if (scenario) {
        result = session.RunScenario(*scenario, scenario_report);
      } else if (plan->baseline_case_excluded && baseline_dependents.contains(case_id)) {
        result.status = ResultStatus::FailingSkip;
        result.reason_code = "baseline-case-excluded";
      } else if (const auto it = registered.find(case_id); it != registered.end()) {
        result = it->second.run(session);
      } else {
        result.status = ResultStatus::FailingSkip;
        result.reason_code = "case-not-registered";
      }
      result.duration_ms =
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started_at)
                                    .count());
      if (!scenario && result.status != ResultStatus::Pass) {
        result.failure_directory = FailureDirectory(output_path, result);
        session.CaptureFailureArtifacts(result, output_path);
        session.AppendPostFailureReads(result.failure_directory / "failure.log");
      }
      results.push_back(std::move(result));
    }
  }

  const bool wrote_report =
      WriteReports(output_path, *target, results, *plan, scenario ? &scenario_report : nullptr);
  const auto summary = SummarizeResults(results);
  OleUninitialize();
  if (!wrote_report) return 70;
  std::cout << "Report: " << (output_path / "report.md").string() << "\n";
  if (summary.failed > 0) return 1;
  if (summary.failing_skipped > 0) return 2;
  return 0;
}
