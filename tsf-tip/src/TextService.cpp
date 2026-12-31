#include "azookey/tsf/TextService.h"

#include <imm.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <new>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include "azookey/core/BatchConversionChunker.h"
#include "azookey/core/CalculatorRewriter.h"
#include "azookey/core/CandidatePage.h"
#include "azookey/core/DateTimeRewriter.h"
#include "azookey/core/EtwLogger.h"
#include "azookey/core/KanaInput.h"
#include "azookey/core/KatakanaRewriter.h"
#include "azookey/core/MixedRomajiSplitter.h"
#include "azookey/core/NumberRewriter.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/core/SecureApps.h"
#include "azookey/core/SymbolRewriter.h"
#include "azookey/core/UserActionMap.h"
#include "azookey/core/Utf8.h"
#include "azookey/ipc/HandshakeToken.h"
#include "azookey/ipc/Limits.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/ipc/TraceId.h"
#include "azookey/logging/Phase.h"
#include "azookey/logging/RuntimeLogger.h"
#include "azookey/tsf/AiInputGuard.h"
#include "azookey/tsf/BracketEditSession.h"
#include "azookey/tsf/CaretRectResolver.h"
#include "azookey/tsf/DisplayAttribute.h"
#include "azookey/tsf/DpiScaling.h"
#include "azookey/tsf/IpcReconnectBackoff.h"
#include "azookey/tsf/LeftContextReader.h"
#include "azookey/tsf/ReconversionFunction.h"
#include "azookey/tsf/SettingsLauncher.h"
#include "azookey/tsf/TextServiceFactory.h"
#include "azookey/tsf/TipRuntimeLog.h"
#include "azookey/tsf/TipSettingsWriter.h"

namespace {

constexpr const char* kTipVersion = "0.1.0";

azookey::core::EtwGuid TraceGuid(const std::string& value) {
  azookey::core::EtwGuid bytes{};
  GUID guid{};
  if (value.size() != 36) return bytes;
  const std::wstring wide = L"{" + std::wstring(value.begin(), value.end()) + L"}";
  if (SUCCEEDED(CLSIDFromString(wide.c_str(), &guid)))
    std::memcpy(bytes.data(), &guid, sizeof(guid));
  return bytes;
}
constexpr uint32_t kQueryCandidatesFastTimeoutMs = 150;
constexpr uint32_t kReconversionResponseTimeoutMs = 750;
constexpr uint32_t kCancelConnectTimeoutMs = 200;
constexpr uint32_t kCancelHandshakeTimeoutMs = 500;
constexpr uint32_t kTimeoutCancelConnectTimeoutMs = 10;
constexpr uint32_t kTimeoutCancelHandshakeTimeoutMs = 10;

// Attempt cap on the CommitObservation resend backlog (DEV-554). It keeps one
// observation the host always rejects from starving QueryCandidates, which is
// drained after this queue on every worker iteration. The companion queue-length
// cap is ipc::kMaxQueuedCommitObservations, shared with the host so it can size
// its dedupe ring to cover what the connected TIPs can still resend.
constexpr uint32_t kMaxCommitObservationSendAttempts = 3;

std::string CreateIpcClientId() {
  GUID guid{};
  if (FAILED(CoCreateGuid(&guid))) return {};

  char buffer[37]{};
  const int written = std::snprintf(
      buffer, sizeof(buffer), "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
      static_cast<unsigned long>(guid.Data1), static_cast<unsigned int>(guid.Data2),
      static_cast<unsigned int>(guid.Data3), static_cast<unsigned int>(guid.Data4[0]),
      static_cast<unsigned int>(guid.Data4[1]), static_cast<unsigned int>(guid.Data4[2]),
      static_cast<unsigned int>(guid.Data4[3]), static_cast<unsigned int>(guid.Data4[4]),
      static_cast<unsigned int>(guid.Data4[5]), static_cast<unsigned int>(guid.Data4[6]),
      static_cast<unsigned int>(guid.Data4[7]));
  return written == 36 ? std::string(buffer, 36) : std::string();
}

using azookey::tsf::LogComBoundaryException;
using azookey::tsf::TipRuntimeLogger;

azookey::logging::RuntimeLogSafeText SafeLogText(std::string value) {
  return azookey::logging::RuntimeLogSafeText(std::move(value));
}

void RuntimeLog(azookey::logging::RuntimeLogLevel level, std::string_view event,
                std::initializer_list<azookey::logging::RuntimeLogField> fields = {},
                azookey::core::PrivacyPolicy privacy = {}) {
  azookey::tsf::TipRuntimeLog(TipRuntimeLogger(), level, event, fields, privacy);
}

// Both optional TIP streams require an exact 1 in addition to AZOOKEY_LOG=1.
bool LoggingRequested(const char* name) noexcept {
  char value[2] = {};
  return GetEnvironmentVariableA(name, value, sizeof(value)) == 1 && value[0] == '1';
}

// A character key or anything else; the key itself is never logged.
std::string_view KeyPathKeyClass(WPARAM key) noexcept {
  const bool character = (key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9') ||
                         (key >= VK_OEM_1 && key <= VK_OEM_3) ||
                         (key >= VK_OEM_4 && key <= VK_OEM_8) || key == VK_OEM_102;
  return character ? "char" : "control";
}

uint64_t KeyPathPendingLength(const std::string& romaji, const std::string& preedit) noexcept {
  return static_cast<uint64_t>(romaji.size() + preedit.size());
}

// Records why a reconversion step stopped or what it produced. The selected
// text and the candidates are never logged.
void LogReconversion(std::string_view stage, std::string_view result, HRESULT hr = S_OK,
                     uint64_t count = 0) noexcept {
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "reconversion",
               {{"stage", SafeLogText(std::string(stage))},
                {"result", SafeLogText(std::string(result))},
                {"hr", static_cast<int64_t>(hr)},
                {"count", count}});
  } catch (...) {
  }
}

std::string NewTraceIdNoThrow() noexcept {
  try {
    return azookey::ipc::GenerateTraceId();
  } catch (...) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!reported.test_and_set()) {
      try {
        RuntimeLog(azookey::logging::RuntimeLogLevel::Error, "trace_id_generation_failed");
      } catch (...) {
      }
    }
    return {};
  }
}

void TracePhase(const std::string& trace_id, azookey::logging::Phase phase,
                double latency_ms) noexcept {
  try {
    if (!TipRuntimeLogger().enabled() || trace_id.empty()) return;
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "trace_phase",
               {{"trace_id", SafeLogText(trace_id)},
                {"phase", SafeLogText(std::string(azookey::logging::PhaseName(phase)))},
                {"latency_ms", latency_ms}});
  } catch (...) {
  }
}

void TraceKeyDown(const std::string& trace_id) noexcept {
  try {
    if (!TipRuntimeLogger().enabled() || trace_id.empty()) return;
    RuntimeLog(
        azookey::logging::RuntimeLogLevel::Info, "trace_phase",
        {{"trace_id", SafeLogText(trace_id)},
         {"phase",
          SafeLogText(std::string(azookey::logging::PhaseName(azookey::logging::Phase::KeyDown)))},
         {"t_ms", 0.0}});
  } catch (...) {
  }
}

class ScopedTracePhase {
 public:
  ScopedTracePhase(const std::string& trace_id, azookey::logging::Phase phase)
      : trace_id_(trace_id), phase_(phase) {
    if (TipRuntimeLogger().enabled() && !trace_id.empty())
      start_ = std::chrono::steady_clock::now();
  }
  ~ScopedTracePhase() noexcept {
    if (start_ == std::chrono::steady_clock::time_point{}) return;
    try {
      TracePhase(
          trace_id_, phase_,
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_)
              .count());
    } catch (...) {
    }
  }

 private:
  const std::string& trace_id_;
  azookey::logging::Phase phase_;
  std::chrono::steady_clock::time_point start_{};
};

void LogCandidateUiBegin(const azookey::tsf::CandidateUiBeginObservation& observation,
                         void*) noexcept {
  try {
    const auto process_id = static_cast<uint64_t>(GetCurrentProcessId());
    if (FAILED(observation.result)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Error, "candidate_ui_begin_failed",
                 {{"ui_less", observation.ui_less},
                  {"ui_element_mgr_available", observation.ui_element_mgr_available},
                  {"pb_show_available", observation.pb_show_available},
                  {"pb_show", observation.pb_show},
                  {"tip_draws", observation.tip_draws},
                  {"ui_element_id", static_cast<uint64_t>(observation.ui_element_id)},
                  {"process_id", process_id},
                  {"error_code", SafeLogText("business")},
                  {"hresult", static_cast<int64_t>(observation.result)}});
      azookey::core::EtwLogger::LogError(azookey::core::EtwModule::Tip,
                                         azookey::core::EtwErrorCode::Business, observation.result);
      return;
    }
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "candidate_ui_begin",
               {{"ui_less", observation.ui_less},
                {"ui_element_mgr_available", observation.ui_element_mgr_available},
                {"pb_show_available", observation.pb_show_available},
                {"pb_show", observation.pb_show},
                {"tip_draws", observation.tip_draws},
                {"ui_element_id", static_cast<uint64_t>(observation.ui_element_id)},
                {"process_id", process_id}});
  } catch (...) {
    // Candidate UI routing must not fail because best-effort diagnostics failed.
  }
}

std::wstring Utf8ToWide(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int len =
      MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
  if (len <= 0) return {};
  std::wstring result(len, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), result.data(), len);
  return result;
}

// Only these fixed strings may reach the candidate UI. Never display a Host
// response body, user input, or an API key as an error message.
std::wstring BatchAiFailureNotice(const std::string& error_class) {
  if (error_class == "Auth") return L"AI整文に失敗しました。APIキーを確認してください。";
  if (error_class == "RateLimit")
    return L"AI整文が混み合っています。少し待って再試行してください。";
  if (error_class == "Timeout") return L"AI整文から応答がありません。再試行してください。";
  if (error_class == "KeyReentry") return L"APIキーを再入力してください。";
  return {};
}

// The half-width form of an explicit punctuation mark (spec section 3.5).
const char* HalfwidthPunctuation(const std::string& reading) {
  if (reading == "、") return ",";
  if (reading == "。") return ".";
  if (reading == "？") return "?";
  if (reading == "！") return "!";
  return nullptr;
}

bool IsStandalonePunctuation(const std::string& reading) {
  return HalfwidthPunctuation(reading) != nullptr;
}

std::vector<azookey::ipc::CandidateField> StandalonePunctuationCandidates(
    const std::string& reading) {
  return {{reading, reading, 0.0, "fallback"},
          {HalfwidthPunctuation(reading), reading, 0.0, "fallback"}};
}

std::vector<azookey::tsf::TipCandidate> BuildTipCandidates(
    const std::string& reading, std::vector<azookey::ipc::CandidateField> candidates,
    bool number_rewriter_enabled, bool katakana_rewriter_enabled,
    bool symbol_rewriter_enabled = false,
    const std::vector<azookey::core::Candidate>& dynamic_candidates = {},
    std::shared_ptr<const azookey::tsf::CandidateExposureOrigin> exposure_origin = {}) {
  if (IsStandalonePunctuation(reading)) {
    auto local = StandalonePunctuationCandidates(reading);
    return {{std::move(local[0]), "", true}, {std::move(local[1]), "半角", true}};
  }
  std::vector<azookey::tsf::TipCandidate> result;
  result.reserve(candidates.size() + dynamic_candidates.size() + 8);
  for (auto& candidate : candidates) {
    auto description = candidate.description;
    result.push_back({std::move(candidate), std::move(description), false, exposure_origin,
                      static_cast<uint32_t>(result.size())});
  }

  auto is_duplicate = [&](const azookey::core::Candidate& item) {
    return std::any_of(result.begin(), result.end(), [&](const auto& candidate) {
      return candidate.field.surface == item.surface;
    });
  };
  auto to_tip_candidate = [](const azookey::core::Candidate& item) {
    azookey::ipc::CandidateField candidate;
    candidate.surface = item.surface;
    candidate.reading = item.reading;
    candidate.score = item.score;
    candidate.source =
        item.source == azookey::core::CandidateSource::Symbol ? "symbol" : "heuristic";
    return azookey::tsf::TipCandidate{std::move(candidate), item.description, true};
  };

  // M62-E (spec §20.8): right after the first candidate, never into an empty
  // list (live conversion shows the head). The tail rewriters below then skip
  // what the dynamic candidates already added.
  if (!result.empty()) {
    auto insert_at = result.begin() + 1;
    for (const auto& item : dynamic_candidates) {
      if (is_duplicate(item)) continue;
      insert_at = result.insert(insert_at, to_tip_candidate(item)) + 1;
    }
  }

  auto append_rewritten = [&](const std::vector<azookey::core::Candidate>& rewritten) {
    for (const auto& item : rewritten) {
      if (is_duplicate(item)) continue;
      result.push_back(to_tip_candidate(item));
    }
  };

  if (number_rewriter_enabled) {
    append_rewritten(azookey::core::ExpandNumberCandidates(reading));
  }
  if (katakana_rewriter_enabled) {
    append_rewritten(azookey::core::ExpandKatakanaCandidates(reading));
  }
  if (symbol_rewriter_enabled) {
    std::vector<azookey::core::Candidate> seeds;
    for (const auto& item : result) {
      azookey::core::Candidate seed;
      seed.surface = item.field.surface;
      seeds.push_back(std::move(seed));
    }
    const auto original_size = seeds.size();
    azookey::core::AppendSymbolChain(seeds, reading);
    seeds.erase(seeds.begin(), seeds.begin() + static_cast<std::ptrdiff_t>(original_size));
    append_rewritten(seeds);
  }
  return result;
}

// A candidate the Host converted from `reading`, so its surface may be observed
// for it without the user having picked it from the window.
bool IsHostConversionOf(const azookey::tsf::TipCandidate& candidate, const std::string& reading) {
  const auto& source = candidate.field.source;
  return !candidate.local && candidate.field.reading == reading && source != "symbol" &&
         source != "emoji" && source != "llm" && source != "privacy-fallback" &&
         source != "fallback";
}

// Candidates the TIP can offer on its own while the Host cannot answer (spec
// §8.3 degraded mode): the kana reading as typed plus its katakana forms. The
// reading already went through the TIP's own romaji -> kana conversion, so no
// Host is needed. source "fallback" keeps them out of CommitObservation.
std::vector<azookey::ipc::CandidateField> BuildLocalFallbackCandidates(const std::string& reading) {
  if (IsStandalonePunctuation(reading)) return StandalonePunctuationCandidates(reading);
  // Always at least the reading itself, so even an empty segment keeps one
  // candidate for the candidate UI and the batch commit.
  std::vector<azookey::ipc::CandidateField> result;
  result.push_back({reading, reading, 0.0, "fallback"});
  for (const auto& katakana : azookey::core::ExpandKatakanaCandidates(reading)) {
    if (katakana.surface == reading) continue;
    result.push_back({katakana.surface, reading, 0.0, "fallback"});
  }
  return result;
}

std::vector<azookey::tsf::CandidateViewItem> BuildCandidateViews(
    const std::vector<azookey::tsf::TipCandidate>& candidates) {
  std::vector<azookey::tsf::CandidateViewItem> items;
  items.reserve(candidates.size());
  for (const auto& candidate : candidates) {
    azookey::tsf::CandidateViewItem item{Utf8ToWide(candidate.field.surface),
                                         Utf8ToWide(candidate.description)};
    if (const auto& origin = candidate.exposure_origin) {
      item.exposure_id = std::shared_ptr<const std::string>(origin, &origin->id);
      item.response_index = candidate.response_index;
    }
    items.push_back(std::move(item));
  }
  return items;
}

std::vector<azookey::ipc::CandidateField> CandidateFields(
    const std::vector<azookey::tsf::TipCandidate>& candidates) {
  std::vector<azookey::ipc::CandidateField> fields;
  fields.reserve(candidates.size());
  for (const auto& candidate : candidates) fields.push_back(candidate.field);
  return fields;
}

std::vector<azookey::ipc::CandidateField> HostCandidateFields(
    const std::vector<azookey::tsf::TipCandidate>& candidates) {
  std::vector<azookey::ipc::CandidateField> fields;
  fields.reserve(candidates.size());
  for (const auto& candidate : candidates) {
    if (!candidate.local && candidate.field.source != "symbol" && candidate.field.source != "emoji")
      fields.push_back(candidate.field);
  }
  return fields;
}

#ifdef AZOOKEY_TSF_TESTING
std::atomic<const azookey::tsf::testing::KeyStateHooksForTest*> g_key_state_hooks{nullptr};
#endif

// The thread's key state, which tests pin through KeyStateHooksForTest (DEV-1828).
SHORT TipGetKeyState(int vk) {
#ifdef AZOOKEY_TSF_TESTING
  if (const auto* hooks = g_key_state_hooks.load(std::memory_order_acquire))
    return hooks->get_key_state(vk);
#endif
  return GetKeyState(vk);
}

BOOL TipGetKeyboardState(PBYTE state) {
#ifdef AZOOKEY_TSF_TESTING
  if (const auto* hooks = g_key_state_hooks.load(std::memory_order_acquire))
    return hooks->get_keyboard_state(state);
#endif
  return GetKeyboardState(state);
}

BOOL TipSetKeyboardState(LPBYTE state) {
#ifdef AZOOKEY_TSF_TESTING
  if (const auto* hooks = g_key_state_hooks.load(std::memory_order_acquire))
    return hooks->set_keyboard_state(state);
#endif
  return SetKeyboardState(state);
}

bool IsVirtualKeyDown(int vk) { return (TipGetKeyState(vk) & 0x8000) != 0; }

template <typename IsDown>
uint32_t ReadKeyModifiers(IsDown is_down) {
  uint32_t modifiers = 0;
  if (is_down(VK_SHIFT)) modifiers |= azookey::core::kModifierShift;
  if (is_down(VK_CONTROL) || is_down(VK_LCONTROL) || is_down(VK_RCONTROL))
    modifiers |= azookey::core::kModifierCtrl;
  if (is_down(VK_MENU) || is_down(VK_LMENU) || is_down(VK_RMENU))
    modifiers |= azookey::core::kModifierAlt;
  if (is_down(VK_LWIN) || is_down(VK_RWIN)) modifiers |= azookey::core::kModifierWin;
  return modifiers;
}

uint32_t CurrentKeyModifiers() { return ReadKeyModifiers(IsVirtualKeyDown); }

bool HasSystemModifier(uint32_t modifiers) {
  return (modifiers & (azookey::core::kModifierCtrl | azookey::core::kModifierAlt |
                       azookey::core::kModifierWin)) != 0;
}

// The previous key state of a key message: set while a held key repeats.
constexpr LPARAM kKeyWasDown = LPARAM{1} << 30;

// Ctrl+Shift+Space, the batch correction hotkey (proofread-view-spec §2.1).
bool IsProofreadKey(WPARAM key, uint32_t modifiers) {
  return key == VK_SPACE &&
         modifiers == (azookey::core::kModifierCtrl | azookey::core::kModifierShift);
}

// First layer of the key pipeline (docs/legacy-parity-spec.md §1.5.3). The TIP
// derives the state kind from its composition and candidate window, or from the
// core Unicode input state while that is active, and drops actions whose
// effects it does not implement (replace suggestion and its double taps).
// `segment_resize` maps Shift+Left / Shift+Right of Selecting to the resize of
// the first segment (segment-editing-spec §4), as a normal conversion takes them.
std::optional<azookey::core::UserActionEvent> MapTipKey(WPARAM key, uint32_t modifiers,
                                                        bool has_preedit, bool cand_visible,
                                                        bool unicode_active,
                                                        bool segment_resize = false) {
  using azookey::core::InputStateKind;
  using azookey::core::UserAction;
  const InputStateKind kind = unicode_active ? InputStateKind::UnicodeInput
                              : cand_visible ? InputStateKind::Selecting
                              : has_preedit  ? InputStateKind::Composing
                                             : InputStateKind::Idle;
  auto event =
      azookey::core::MapUserAction(static_cast<uint32_t>(key), modifiers, kind, segment_resize);
  if (!event) return std::nullopt;
  switch (event->action) {
    case UserAction::Input:
    case UserAction::Backspace:
    case UserAction::Forward:
    case UserAction::Backward:
    case UserAction::Up:
    case UserAction::Down:
    case UserAction::StartConversion:
    case UserAction::NextCandidate:
    case UserAction::PrevCandidate:
    case UserAction::SelectByDigit:
    case UserAction::Commit:
    case UserAction::Cancel:
    case UserAction::ToggleHankaku:
    case UserAction::ToggleHiraKata:
    case UserAction::ToggleAlnum:
    case UserAction::StartUnicodeInput:
    case UserAction::Forget:
    case UserAction::ToggleDebugWindow:
    case UserAction::CommitHiragana:
    case UserAction::CommitKatakana:
    case UserAction::CommitHalfwidthKatakana:
    case UserAction::CommitFullwidthRoman:
    case UserAction::CommitHalfwidthRoman:
    case UserAction::UndoCommit:
    case UserAction::ShrinkSegment:
    case UserAction::ExtendSegment:
      return event;
    default:
      return std::nullopt;
  }
}

// The keys the reconversion list takes as a candidate list (legacy-parity-spec
// §1.4「候補のページ」): PageUp / PageDown and the digits 1-9, numpad included,
// as while Selecting. nullopt for every other key, Shift+digits among them.
std::optional<azookey::core::UserActionEvent> ReconversionListPageOrDigit(WPARAM key,
                                                                          uint32_t modifiers) {
  auto event = MapTipKey(key, modifiers, /*has_preedit=*/true, /*cand_visible=*/true,
                         /*unicode_active=*/false);
  if (event && (event->by_page || event->action == azookey::core::UserAction::SelectByDigit))
    return event;
  return std::nullopt;
}

const char* InputStateKindName(azookey::core::InputStateKind kind) {
  using azookey::core::InputStateKind;
  switch (kind) {
    case InputStateKind::Idle:
      return "Idle";
    case InputStateKind::Composing:
      return "Composing";
    case InputStateKind::Previewing:
      return "Previewing";
    case InputStateKind::Selecting:
      return "Selecting";
    case InputStateKind::ReplaceSuggestion:
      return "ReplaceSuggestion";
    case InputStateKind::UnicodeInput:
      return "UnicodeInput";
  }
  return "Unknown";
}

// Hex digits typed in Unicode input mode, independent of the keyboard layout.
// Shift+digit is a symbol on every layout, so only the unshifted digit row and
// the numpad count as digits (spec §6.1 accepts [0-9a-fA-F]).
std::optional<char32_t> UnicodeInputCodepoint(WPARAM key, uint32_t modifiers) {
  const bool shift = (modifiers & azookey::core::kModifierShift) != 0;
  if ((key >= '0' && key <= '9' && !shift) || (key >= 'A' && key <= 'Z'))
    return static_cast<char32_t>(key);
  if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9)
    return static_cast<char32_t>(U'0' + (key - VK_NUMPAD0));
  return std::nullopt;
}

bool IsUnicodeHexKey(WPARAM key, uint32_t modifiers) {
  const auto cp = UnicodeInputCodepoint(key, modifiers);
  return cp && ((*cp >= U'0' && *cp <= U'9') || (*cp >= U'A' && *cp <= U'F'));
}

// Mirrors core's Unicode range check (spec §6.3): 1-8 hex digits naming a
// scalar value, surrogates excluded.
bool IsUnicodeScalarHex(const std::string& hex) {
  if (hex.empty() || hex.size() > 8) return false;
  uint64_t value = 0;
  for (const char c : hex) {
    if (c >= '0' && c <= '9')
      value = value * 16 + static_cast<uint64_t>(c - '0');
    else if (c >= 'A' && c <= 'F')
      value = value * 16 + static_cast<uint64_t>(c - 'A' + 10);
    else
      return false;
  }
  return value <= 0x10FFFF && !(value >= 0xD800 && value <= 0xDFFF);
}

bool IsModifierOnlyKey(WPARAM key) {
  switch (key) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_CAPITAL:
    case VK_NUMLOCK:
    case VK_SCROLL:
    case VK_PROCESSKEY:
      return true;
    default:
      return false;
  }
}

std::vector<std::string> TopCandidateSurfaces(
    const std::vector<azookey::ipc::CandidateField>& list) {
  std::vector<std::string> surfaces;
  for (const auto& candidate : list) {
    if (surfaces.size() >= azookey::tsf::kDebugLogTopCandidates) break;
    surfaces.push_back(candidate.surface);
  }
  return surfaces;
}

uint32_t ElapsedMs(std::chrono::steady_clock::time_point since) {
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - since)
                           .count();
  return elapsed < 0 ? 0u : static_cast<uint32_t>(std::min<long long>(elapsed, UINT32_MAX));
}

bool IsActionKey(const std::optional<azookey::core::UserActionEvent>& event,
                 azookey::core::UserAction action) {
  return event && event->action == action;
}

// The form an F6-F10 key commits (tsf-deep-integration-spec §3.6).
std::optional<azookey::core::CommitForm> CommitFormFor(
    const std::optional<azookey::core::UserActionEvent>& event) {
  using azookey::core::CommitForm;
  using azookey::core::UserAction;
  if (!event) return std::nullopt;
  switch (event->action) {
    case UserAction::CommitHiragana:
      return CommitForm::Hiragana;
    case UserAction::CommitKatakana:
      return CommitForm::Katakana;
    case UserAction::CommitHalfwidthKatakana:
      return CommitForm::HalfwidthKatakana;
    case UserAction::CommitFullwidthRoman:
      return CommitForm::FullwidthRoman;
    case UserAction::CommitHalfwidthRoman:
      return CommitForm::HalfwidthRoman;
    default:
      return std::nullopt;
  }
}

std::optional<char> TranslateAsciiDecimalDigit(WPARAM virtual_key, LPARAM key_data) {
  if (virtual_key >= VK_NUMPAD0 && virtual_key <= VK_NUMPAD9) {
    return static_cast<char>('0' + (virtual_key - VK_NUMPAD0));
  }
  if (virtual_key < '0' || virtual_key > '9') return std::nullopt;

  std::array<BYTE, 256> keyboard_state{};
  if (!TipGetKeyboardState(keyboard_state.data())) return std::nullopt;

  const HKL keyboard_layout = GetKeyboardLayout(0);
  UINT scan_code = static_cast<UINT>((static_cast<ULONG_PTR>(key_data) >> 16) & 0xff);
  if (scan_code == 0) {
    scan_code = MapVirtualKeyExW(static_cast<UINT>(virtual_key), MAPVK_VK_TO_VSC, keyboard_layout);
  }

  std::array<WCHAR, 4> translated{};
  constexpr UINT kDoNotChangeKeyboardState = 1u << 2;
  const int translated_count = ToUnicodeEx(
      static_cast<UINT>(virtual_key), scan_code, keyboard_state.data(), translated.data(),
      static_cast<int>(translated.size()), kDoNotChangeKeyboardState, keyboard_layout);
  if (translated_count != 1 || translated[0] < L'0' || translated[0] > L'9') {
    return std::nullopt;
  }
  return static_cast<char>(translated[0]);
}

#ifdef AZOOKEY_TSF_TESTING
azookey::tsf::testing::TranslateAsciiDecimalDigitFnForTest g_translate_ascii_decimal_digit =
    &TranslateAsciiDecimalDigit;
#endif

std::optional<char> CurrentAsciiDecimalDigit(WPARAM virtual_key, LPARAM key_data) {
#ifdef AZOOKEY_TSF_TESTING
  return g_translate_ascii_decimal_digit(virtual_key, key_data);
#else
  return TranslateAsciiDecimalDigit(virtual_key, key_data);
#endif
}

// A digit typed into the reading: the unshifted digit row and the numpad. A
// Shift+digit is a symbol even on a layout whose Shift makes the digit
// (spec section 3.5).
std::optional<char> TypedDecimalDigit(WPARAM virtual_key, LPARAM key_data, uint32_t modifiers) {
  if ((modifiers & azookey::core::kModifierShift) != 0 && virtual_key >= '0' && virtual_key <= '9')
    return std::nullopt;
  return CurrentAsciiDecimalDigit(virtual_key, key_data);
}

struct OemCompositionSymbol {
  char raw;
  std::string surface;
};

// 、 。 ？ ！: they start a composition on their own and keep a half-width
// candidate (spec section 3.5). The numpad's half-width . is not one.
bool IsExplicitPunctuation(const std::optional<OemCompositionSymbol>& symbol) {
  return symbol && (symbol->surface == "、" || symbol->surface == "。" || symbol->surface == "？" ||
                    symbol->surface == "！");
}

// The reading the Host gives an English candidate: raw romaji, printable ASCII
// without spaces (docs/inline-english-candidate-spec.md §6.4). A kana reading
// with an English tag (an M48 dictionary word) does not qualify.
bool IsRawRomajiReading(const std::string& reading) {
  return !reading.empty() &&
         std::all_of(reading.begin(), reading.end(), [](char c) { return c > 0x20 && c < 0x7F; });
}

constexpr auto kEnglishCandidateTag = static_cast<uint8_t>(azookey::core::CandidateTag::English);

// M63-B (docs/mixed-english-auto-conversion-spec.md sections 9.2 and 11):
// whether a candidate's segments can be observed one by one. Each has a
// surface and a reading, an English one a raw romaji reading, and their
// surfaces join to the candidate's: the TIP never cuts the surface at the
// offsets. One segment is the whole candidate, observed as it is.
bool UsableCandidateSegments(const azookey::ipc::CandidateField& candidate) {
  if (candidate.segments.size() < 2) return false;
  std::string joined;
  for (const auto& segment : candidate.segments) {
    if (segment.surface.empty() || segment.reading.empty() || segment.auto_punctuation)
      return false;
    if (segment.tag == kEnglishCandidateTag && !IsRawRomajiReading(segment.reading)) return false;
    joined += segment.surface;
  }
  return joined == candidate.surface;
}

// Section 11: the English segments of the first candidate shown that the
// chosen one does not keep in English, each as the English candidate of one
// segment that the Host records as turned down. A segment is kept when the
// chosen candidate has it as an English segment or, without segments, shows
// its surface. Only a first candidate of several segments: a one-word first
// candidate is in `shown` as it is.
std::vector<azookey::ipc::CandidateField> TurnedDownEnglish(
    const std::vector<azookey::tsf::TipCandidate>& shown,
    const azookey::ipc::CandidateField& chosen) {
  std::vector<azookey::ipc::CandidateField> turned_down;
  if (shown.empty() || shown.front().local || shown.front().field.segments.size() < 2)
    return turned_down;
  const auto& first = shown.front().field;
  if (first.surface == chosen.surface) return turned_down;
  for (const auto& segment : first.segments) {
    if (segment.tag != kEnglishCandidateTag || segment.surface.empty() ||
        segment.end_char <= segment.start_char || !IsRawRomajiReading(segment.reading))
      continue;
    const bool kept =
        std::any_of(chosen.segments.begin(), chosen.segments.end(),
                    [&](const azookey::ipc::LiveSegment& other) {
                      return other.tag == kEnglishCandidateTag && other.reading == segment.reading;
                    }) ||
        (chosen.segments.empty() && chosen.surface.find(segment.surface) != std::string::npos);
    const bool listed = std::any_of(turned_down.begin(), turned_down.end(),
                                    [&](const auto& c) { return c.reading == segment.reading; });
    if (kept || listed) continue;
    azookey::ipc::CandidateField english;
    english.surface = segment.surface;
    english.reading = segment.reading;
    english.score = segment.score;
    english.source = first.source;
    english.tag = kEnglishCandidateTag;
    auto alone = segment;
    alone.start_char = 0;
    alone.end_char = segment.end_char - segment.start_char;
    english.segments = {std::move(alone)};
    turned_down.push_back(std::move(english));
  }
  return turned_down;
}

std::string ApplyDefaultCompositionPunctuation(const std::string& text) {
  std::string surface;
  for (const char c : text) {
    switch (c) {
      case ',':
        surface += "、";
        break;
      case '.':
        surface += "。";
        break;
      case '?':
        surface += "？";
        break;
      case '!':
        surface += "！";
        break;
      default:
        surface.push_back(c);
        break;
    }
  }
  return surface;
}

std::optional<WCHAR> TranslateKeyboardCharacter(WPARAM virtual_key, LPARAM key_data) {
  if (virtual_key > 255) return std::nullopt;
  std::array<BYTE, 256> keyboard_state{};
  if (!TipGetKeyboardState(keyboard_state.data())) return std::nullopt;

  const HKL keyboard_layout = GetKeyboardLayout(0);
  UINT scan_code = static_cast<UINT>((static_cast<ULONG_PTR>(key_data) >> 16) & 0xff);
  if (scan_code == 0) {
    scan_code = MapVirtualKeyExW(static_cast<UINT>(virtual_key), MAPVK_VK_TO_VSC, keyboard_layout);
  }

  std::array<WCHAR, 4> translated{};
  constexpr UINT kDoNotChangeKeyboardState = 1u << 2;
  const int translated_count = ToUnicodeEx(
      static_cast<UINT>(virtual_key), scan_code, keyboard_state.data(), translated.data(),
      static_cast<int>(translated.size()), kDoNotChangeKeyboardState, keyboard_layout);
  if (translated_count != 1) return std::nullopt;
  return translated[0];
}

// The keys whose character the reading may take as a full-width symbol
// (spec section 3.5): the OEM keys and the digit row, whose Shift state makes
// a symbol on most layouts.
std::optional<WCHAR> TranslateOemCompositionCharacter(WPARAM virtual_key, LPARAM key_data) {
  const bool oem = (virtual_key >= VK_OEM_1 && virtual_key <= VK_OEM_3) ||
                   (virtual_key >= VK_OEM_4 && virtual_key <= VK_OEM_8) ||
                   virtual_key == VK_OEM_102;
  if (!oem && (virtual_key < '0' || virtual_key > '9')) return std::nullopt;
  return TranslateKeyboardCharacter(virtual_key, key_data);
}

#ifdef AZOOKEY_TSF_TESTING
azookey::tsf::testing::TranslateOemCompositionCharacterFnForTest
    g_translate_oem_composition_character = &TranslateOemCompositionCharacter;
azookey::tsf::testing::TranslateOemCompositionCharacterFnForTest g_translate_bracket_character =
    &TranslateKeyboardCharacter;
azookey::tsf::testing::TranslateOemCompositionCharacterFnForTest
    g_translate_custom_romaji_character = &TranslateKeyboardCharacter;
#endif

std::optional<WCHAR> CurrentBracketCharacter(WPARAM key, LPARAM key_data) {
#ifdef AZOOKEY_TSF_TESTING
  return g_translate_bracket_character(key, key_data);
#else
  return TranslateKeyboardCharacter(key, key_data);
#endif
}

// The letter a romaji key feeds. Shift alone decides its case, never CapsLock,
// so a capital rule of a custom table matches Shift-typed letters only
// (legacy-parity-spec §5.1); the built-in table folds the case.
char TypedRomajiLetter(WPARAM key, uint32_t modifiers) {
  return (modifiers & azookey::core::kModifierShift) != 0 ? static_cast<char>(key)
                                                          : static_cast<char>(key - 'A' + 'a');
}

std::optional<char> CurrentCustomRomajiCharacter(WPARAM key, LPARAM key_data,
                                                 const azookey::core::RomajiKanaConverter& romaji) {
  if (!romaji.HasCustomTable()) return std::nullopt;
  char ascii = 0;
  if (key >= 'A' && key <= 'Z') {
    ascii = TypedRomajiLetter(key, CurrentKeyModifiers());
  } else {
#ifdef AZOOKEY_TSF_TESTING
    const auto character = g_translate_custom_romaji_character(key, key_data);
#else
    const auto character = TranslateKeyboardCharacter(key, key_data);
#endif
    if (!character || *character < L'!' || *character > L'~') return std::nullopt;
    ascii = static_cast<char>(*character);
  }
  return romaji.CanContinueCustomWith(ascii) ? std::optional<char>(ascii) : std::nullopt;
}

// DEV-1748: whether a ' typed now would end a pending built-in n / nn as ん. The
// batch preedit keeps its romaji raw, so its pending state comes from replaying it.
bool PendingNTakesApostrophe(const azookey::core::RomajiKanaConverter& romaji,
                             const std::string& batch_raw_romaji,
                             const std::shared_ptr<const azookey::core::CustomRomajiTable>& table) {
  if (batch_raw_romaji.empty()) return romaji.SeparatesNWithApostrophe();
  azookey::core::RomajiKanaConverter replay;
  replay.SetCustomTable(table);
  for (const char raw : batch_raw_romaji) replay.Feed(raw);
  return replay.SeparatesNWithApostrophe();
}

// The ' comes from the layout's character, so US (VK_OEM_7) and JIS (Shift+7)
// both reach it. Without a pending n it stays outside the composition.
std::optional<char> CurrentNSeparatorCharacter(
    WPARAM key, LPARAM key_data, const azookey::core::RomajiKanaConverter& romaji,
    const std::string& batch_raw_romaji,
    const std::shared_ptr<const azookey::core::CustomRomajiTable>& table) {
  if (batch_raw_romaji.empty() && !romaji.SeparatesNWithApostrophe()) return std::nullopt;
#ifdef AZOOKEY_TSF_TESTING
  const auto character = g_translate_custom_romaji_character(key, key_data);
#else
  const auto character = TranslateKeyboardCharacter(key, key_data);
#endif
  // Replay the batch romaji only for the ' itself.
  if (character != L'\'' || !PendingNTakesApostrophe(romaji, batch_raw_romaji, table))
    return std::nullopt;
  return '\'';
}

// The bracket key a press stands for. `kana` as for TextService::HandleBracketKey;
// the table's 「 」 pair as romaji's [ ] would (input-style-spec §4.4).
std::optional<WCHAR> BracketCharacter(WPARAM key, LPARAM key_data,
                                      std::optional<std::string_view> kana) {
  return !kana           ? CurrentBracketCharacter(key, key_data)
         : *kana == "「" ? std::optional<WCHAR>(L'[')
         : *kana == "」" ? std::optional<WCHAR>(L']')
                         : std::nullopt;
}

char32_t BracketCodepoint(WCHAR raw, azookey::core::BracketInputMode mode) {
  if (mode == azookey::core::BracketInputMode::AlnumHalf) return raw;
  if (mode == azookey::core::BracketInputMode::AlnumFull) {
    return raw >= L'!' && raw <= L'~' ? static_cast<char32_t>(raw + 0xfee0) : raw;
  }
  switch (raw) {
    case L'[':
      return U'「';
    case L']':
      return U'」';
    case L'(':
      return U'（';
    case L')':
      return U'）';
    case L'{':
      return U'｛';
    case L'}':
      return U'｝';
    default:
      return raw;
  }
}

std::optional<WCHAR> CurrentOemCompositionCharacter(WPARAM virtual_key, LPARAM key_data) {
#ifdef AZOOKEY_TSF_TESTING
  return g_translate_oem_composition_character(virtual_key, key_data);
#else
  return TranslateOemCompositionCharacter(virtual_key, key_data);
#endif
}

// The full-width form the reading takes for a typed symbol, the table of
// tsf-deep-integration-spec section 3.5 (legacy KeyMap+hankaku2zenkaku.swift).
// `-` keeps its romaji role as ー. ¥ has no ASCII form for the batch romaji.
std::optional<OemCompositionSymbol> CompositionSymbolFor(WCHAR typed) {
  static constexpr struct {
    WCHAR typed;
    char raw;
    const char* surface;
  } kTable[] = {
      {L',', ',', "、"},  {L'、', ',', "、"}, {L'.', '.', "。"}, {L'。', '.', "。"},
      {L'?', '?', "？"},  {L'!', '!', "！"},  {L'"', '"', "”"},  {L'#', '#', "＃"},
      {L'$', '$', "＄"},  {L'%', '%', "％"},  {L'&', '&', "＆"}, {L'\'', '\'', "’"},
      {L'(', '(', "（"},  {L')', ')', "）"},  {L'=', '=', "＝"}, {L'~', '~', "〜"},
      {L'|', '|', "｜"},  {L'`', '`', "｀"},  {L'{', '{', "『"}, {L'}', '}', "』"},
      {L'+', '+', "＋"},  {L'*', '*', "＊"},  {L'<', '<', "＜"}, {L'>', '>', "＞"},
      {L'_', '_', "＿"},  {L'-', '-', "ー"},  {L'^', '^', "＾"}, {L'\\', '\\', "＼"},
      {L'¥', '\0', "￥"}, {L'@', '@', "＠"},  {L'[', '[', "「"}, {L']', ']', "」"},
      {L';', ';', "；"},  {L':', ':', "："},  {L'/', '/', "・"},
  };
  for (const auto& entry : kTable) {
    if (entry.typed == typed) return OemCompositionSymbol{entry.raw, entry.surface};
  }
  return std::nullopt;
}

// Whether VK_OEM_5 is the JIS ¥ key, by its scan code from the key message
// or, when a host sends none, from the current layout.
bool IsJisYenKey(LPARAM key_data) {
  constexpr UINT kJisYenScanCode = 0x7D;
  UINT scan_code = static_cast<UINT>((static_cast<ULONG_PTR>(key_data) >> 16) & 0xff);
  if (scan_code == 0) scan_code = MapVirtualKeyExW(VK_OEM_5, MAPVK_VK_TO_VSC, GetKeyboardLayout(0));
  return scan_code == kJisYenScanCode;
}

std::optional<OemCompositionSymbol> TranslateOemCompositionSymbol(WPARAM virtual_key,
                                                                  LPARAM key_data) {
  // Numpad symbols are decided by the key; . and / stay half-width for numbers
  // like 3.14 (spec section 3.5).
  switch (virtual_key) {
    case VK_ADD:
      return OemCompositionSymbol{'+', "＋"};
    case VK_SUBTRACT:
      return OemCompositionSymbol{'-', "ー"};
    case VK_MULTIPLY:
      return OemCompositionSymbol{'*', "＊"};
    case VK_DECIMAL:
      return OemCompositionSymbol{'.', "."};
    case VK_DIVIDE:
      return OemCompositionSymbol{'/', "/"};
    default:
      break;
  }
  const auto translated = CurrentOemCompositionCharacter(virtual_key, key_data);
  // A layout the TIP cannot read still types the long vowel mark with the
  // unshifted key; a Shift or dead key without a character goes to the app.
  if (!translated) {
    if (virtual_key == VK_OEM_MINUS && (TipGetKeyState(VK_SHIFT) & 0x8000) == 0)
      return OemCompositionSymbol{'-', "ー"};
    return std::nullopt;
  }
  // The JIS ¥ key makes U+005C like the ろ key (VK_OEM_102) and the US \ key;
  // its own scan code (0x7D) marks it, and it types ￥ as in legacy.
  if (*translated == L'\\' && virtual_key == VK_OEM_5 && IsJisYenKey(key_data))
    return CompositionSymbolFor(L'¥');
  return CompositionSymbolFor(*translated);
}

// A typed `-` is fed to the romaji converter, which writes ー or continues a
// custom rule.
bool IsLongVowelSymbol(const std::optional<OemCompositionSymbol>& symbol) {
  return symbol && symbol->raw == '-';
}

// The symbol a key types into the reading; the batch romaji, which keeps
// ASCII, leaves a symbol without an ASCII form to the app.
std::optional<OemCompositionSymbol> TypedCompositionSymbol(WPARAM key, LPARAM key_data,
                                                           bool batch) {
  auto symbol = TranslateOemCompositionSymbol(key, key_data);
  if (symbol && batch && symbol->raw == '\0') return std::nullopt;
  return symbol;
}

// The batch romaji keeps the ASCII typed (spec section 3.5); the preview and
// the reading show each symbol of the table in its full-width form.
std::string ApplyCompositionSymbols(const std::string& text) {
  std::string surface;
  for (const char c : text) {
    const auto symbol = c > 0x20 && c < 0x7F && c != '-'
                            ? CompositionSymbolFor(static_cast<WCHAR>(c))
                            : std::nullopt;
    if (symbol)
      surface += symbol->surface;
    else
      surface.push_back(c);
  }
  return surface;
}

#ifdef AZOOKEY_TSF_TESTING
azookey::tsf::testing::MapVirtualKeyToScanCodeFnForTest g_map_virtual_key_to_scan_code = nullptr;
#endif

// The physical key of a key message: bits 16-23 of lParam, or, when a host
// sends none (an injected VK), the current layout's scan code of the VK
// (input-style-spec §4.1).
UINT KeyScanCode(WPARAM key, LPARAM key_data) {
  const UINT scan_code = static_cast<UINT>((static_cast<ULONG_PTR>(key_data) >> 16) & 0xff);
  if (scan_code != 0) return scan_code;
#ifdef AZOOKEY_TSF_TESTING
  if (g_map_virtual_key_to_scan_code) return g_map_virtual_key_to_scan_code(static_cast<UINT>(key));
#endif
  return MapVirtualKeyExW(static_cast<UINT>(key), MAPVK_VK_TO_VSC, GetKeyboardLayout(0));
}

bool IsNumpadKey(WPARAM key) {
  return (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) || key == VK_ADD || key == VK_SUBTRACT ||
         key == VK_MULTIPLY || key == VK_DECIMAL || key == VK_DIVIDE;
}

struct KanaKey {
  std::string_view kana;
  UINT scan_code;
};

bool IsKanaInputStyle(azookey::tsf::TipInputStyle style) {
  using azookey::tsf::TipInputStyle;
  return style == TipInputStyle::KanaJis || style == TipInputStyle::KanaUs;
}

// The selected kana table uses the physical key and Shift (input-style-spec
// §4.1, §4.5). Ctrl, Alt, Win, numpad and extended keys are excluded.
// VK_PACKET's scan code bits carry an injected character.
std::optional<KanaKey> LookupKanaKey(WPARAM key, LPARAM key_data, uint32_t modifiers,
                                     azookey::tsf::TipInputStyle style) {
  if (!IsKanaInputStyle(style) || HasSystemModifier(modifiers) || IsNumpadKey(key) ||
      key == VK_PACKET)
    return std::nullopt;
  const bool extended = ((static_cast<ULONG_PTR>(key_data) >> 24) & 1) != 0;
  const UINT scan_code = KeyScanCode(key, key_data);
  if (scan_code == 0 || scan_code > 0xff) return std::nullopt;
  // The Japanese driver can give the US ろ position a half/full-width VK,
  // including with Shift when ClassifyOpenCloseKey returns None.
  if (scan_code == 0x29 && (key == VK_KANJI || key == VK_OEM_AUTO || key == VK_OEM_ENLW))
    return std::nullopt;
  const bool shift = (modifiers & azookey::core::kModifierShift) != 0;
  const auto lookup = style == azookey::tsf::TipInputStyle::KanaUs ? azookey::core::LookupKanaUs
                                                                   : azookey::core::LookupKanaJis;
  const auto kana = lookup(static_cast<uint8_t>(scan_code), extended, shift);
  if (!kana) return std::nullopt;
  return KanaKey{*kana, scan_code};
}

// Spec §4.1, §4.4: a kana key is typed whatever its VK. Only the window's
// candidate numbers stay: the unshifted 1-9 keys (0x02-0x0A) while it shows.
azookey::core::UserActionEvent KanaKeyEvent(const KanaKey& key, uint32_t modifiers,
                                            bool cand_visible) {
  using azookey::core::UserAction;
  if (cand_visible && (modifiers & azookey::core::kModifierShift) == 0 && key.scan_code >= 0x02 &&
      key.scan_code <= 0x0A)
    return {UserAction::SelectByDigit, 0, modifiers, static_cast<int>(key.scan_code - 0x01)};
  return {UserAction::Input, 0, modifiers, 0};
}

// Spec §4.4: the table's 、 and 。 are the explicit punctuation of
// tsf-deep-integration-spec §3.5, as if typed with , and . in romaji input.
std::optional<OemCompositionSymbol> KanaPunctuationSymbol(std::string_view kana) {
  if (kana == "、") return OemCompositionSymbol{',', "、"};
  if (kana == "。") return OemCompositionSymbol{'.', "。"};
  return std::nullopt;
}

// Spec §4.3: a voicing mark replaces the last kana of the reading when they
// combine and otherwise joins the reading alone; any other kana joins it.
void AppendKana(std::string& reading, std::string_view kana) {
  if (const auto mark = azookey::core::AsVoicingMark(kana)) {
    const auto voiced = azookey::core::ApplyVoicingMark(reading, *mark);
    reading.erase(reading.size() - voiced.replace_bytes);
    reading += voiced.text;
    return;
  }
  reading += kana;
}

char32_t SingleCodepoint(std::string_view text) {
  size_t offset = 0;
  char32_t codepoint = 0;
  return azookey::core::DecodeNextUtf8(text, offset, codepoint) && offset == text.size() ? codepoint
                                                                                         : 0;
}

bool SameComIdentity(IUnknown* lhs, IUnknown* rhs) {
  if (lhs == rhs) return true;
  if (!lhs || !rhs) return lhs == rhs;
  IUnknown* lhs_unknown = nullptr;
  IUnknown* rhs_unknown = nullptr;
  const HRESULT lhs_hr = lhs->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&lhs_unknown));
  const HRESULT rhs_hr = rhs->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&rhs_unknown));
  const bool same = SUCCEEDED(lhs_hr) && SUCCEEDED(rhs_hr) && lhs_unknown == rhs_unknown;
  if (lhs_unknown) lhs_unknown->Release();
  if (rhs_unknown) rhs_unknown->Release();
  return same;
}

// The IUnknown pointer used to compare COM objects; the object stays owned by
// the caller.
const void* ComIdentity(IUnknown* object) {
  if (!object) return nullptr;
  IUnknown* unknown = nullptr;
  if (FAILED(object->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&unknown))) || !unknown)
    return object;
  unknown->Release();
  return unknown;
}

// Window for the per-context restore of a newly focused input context to reach
// the open/close compartment after the initial open state was applied.
constexpr std::chrono::milliseconds kInitialKeyboardOpenGrace{1000};

std::string DescribeKeyboardOpenValue(ITfCompartment* compartment) {
  if (!compartment) return "absent";
  VARIANT value;
  VariantInit(&value);
  const HRESULT hr = compartment->GetValue(&value);
  const char* description = FAILED(hr)          ? "error"
                            : value.vt != VT_I4 ? "unset"
                            : value.lVal != 0   ? "open"
                                                : "closed";
  VariantClear(&value);
  return description;
}

int64_t ReadConversionModeForLog(ITfThreadMgr* thread_mgr) {
  if (!thread_mgr) return -1;
  ITfCompartmentMgr* manager = nullptr;
  if (FAILED(
          thread_mgr->QueryInterface(IID_ITfCompartmentMgr, reinterpret_cast<void**>(&manager))) ||
      !manager)
    return -1;
  ITfCompartment* compartment = nullptr;
  const HRESULT hr =
      manager->GetCompartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, &compartment);
  manager->Release();
  if (FAILED(hr) || !compartment) return -1;
  VARIANT value;
  VariantInit(&value);
  int64_t mode = -1;
  if (SUCCEEDED(compartment->GetValue(&value)) && value.vt == VT_I4) mode = value.lVal;
  VariantClear(&value);
  compartment->Release();
  return mode;
}

// IMM32 keeps an open status per input context (HIMC). Logging it next to the
// compartment shows whether the IMM32 compatibility layer synchronized it.
std::string DescribeImmOpenStatus() {
  const HWND focus = ::GetFocus();
  if (!focus) return "no_focus_window";
  const HIMC himc = ImmGetContext(focus);
  if (!himc) return "no_context";
  const bool open = ImmGetOpenStatus(himc) != FALSE;
  ImmReleaseContext(focus, himc);
  return open ? "open" : "closed";
}

using azookey::tsf::CaretAnchor;
using azookey::tsf::CaretWin32Api;
using azookey::tsf::DefaultCaretWin32Api;
using azookey::tsf::IsUsableTextExtent;

#ifdef AZOOKEY_TSF_TESTING
CaretWin32Api g_caret_win32_api = DefaultCaretWin32Api();
std::optional<bool> g_debug_window_key_enabled_for_test;
std::optional<bool> g_proofread_enabled_for_test;
std::optional<bool> g_settings_menu_writable_for_test;
azookey::tsf::ProofreadSessionServer::ClientVerifier g_proofread_client_verifier_for_test = nullptr;
std::optional<std::chrono::milliseconds> g_proofread_idle_timeout_for_test;
#endif

// F10 opens the menu bar in most applications, so only a Debug build claims it
// for the debug window (legacy-parity-spec §8.1). Tests choose either behavior.
bool DebugWindowKeyEnabled() {
#ifdef AZOOKEY_TSF_TESTING
  if (g_debug_window_key_enabled_for_test) return *g_debug_window_key_enabled_for_test;
#endif
#ifdef _DEBUG
  return true;
#else
  return false;
#endif
}

// proofread-view-spec §2: no batch correction view in an elevated, low or
// AppContainer process. Tests choose either behavior.
bool ProofreadEnabled() {
#ifdef AZOOKEY_TSF_TESTING
  return g_proofread_enabled_for_test.value_or(true);
#else
  return azookey::tsf::ProofreadAllowedInCurrentProcess();
#endif
}

// Spec §4.5: the input indicator menu writes settings.json only where the
// batch correction view may open, so never from an elevated, low or
// AppContainer process.
bool SettingsMenuWritable() {
#ifdef AZOOKEY_TSF_TESTING
  return g_settings_menu_writable_for_test.value_or(true);
#else
  return azookey::tsf::ProofreadAllowedInCurrentProcess();
#endif
}

CaretWin32Api CurrentCaretWin32Api() {
#ifdef AZOOKEY_TSF_TESTING
  return g_caret_win32_api;
#else
  return DefaultCaretWin32Api();
#endif
}

CaretAnchor ResolveCurrentCaretAnchor(const RECT* text_ext_rect,
                                      HWND text_extent_window = nullptr) {
  return azookey::tsf::ResolveCaretAnchor(CurrentCaretWin32Api(), text_ext_rect,
                                          text_extent_window);
}

bool IsExpectedIpcResponse(const azookey::ipc::Envelope& response, uint64_t expected_request_id,
                           azookey::ipc::MessageType expected_type) {
  return (expected_request_id == 0 || response.request_id == expected_request_id) &&
         response.type == expected_type;
}

bool IsFreshQueryResult(bool has_newer_request, uint64_t pending_request_id,
                        uint64_t response_request_id) {
  return !has_newer_request && response_request_id == pending_request_id;
}

#ifdef AZOOKEY_TSF_TESTING
std::atomic<int> g_com_boundary_allocation_failures{0};
std::atomic<int> g_pending_commit_observation_failures{0};
#endif

template <typename T, typename... Args>
T* NewComBoundaryObject(Args&&... args) {
#ifdef AZOOKEY_TSF_TESTING
  if (azookey::tsf::testing::ConsumeComBoundaryAllocationFailureForTest()) {
    return nullptr;
  }
#endif
  return new (std::nothrow) T(std::forward<Args>(args)...);
}

}  // namespace

namespace azookey::tsf {

namespace {
// Fold kana only. Width folding the rest would make unrelated ASCII and
// fullwidth symbols compare equal. LCMapString composes halfwidth dakuten.
std::wstring FoldKana(const std::wstring& text) {
  std::wstring result;
  auto kana = [](wchar_t ch) { return (ch >= L'ぁ' && ch <= L'ヿ') || (ch >= L'ｦ' && ch <= L'ﾟ'); };
  for (size_t i = 0; i < text.size();) {
    if (!kana(text[i])) {
      result += text[i++];
      continue;
    }
    const size_t start = i;
    while (i < text.size() && kana(text[i])) ++i;
    const auto count = static_cast<int>(i - start);
    constexpr DWORD flags = LCMAP_FULLWIDTH | LCMAP_HIRAGANA;
    const int size =
        LCMapStringEx(L"ja-JP", flags, text.data() + start, count, nullptr, 0, nullptr, nullptr, 0);
    if (size <= 0) return {};
    const size_t offset = result.size();
    result.resize(offset + size);
    if (!LCMapStringEx(L"ja-JP", flags, text.data() + start, count, result.data() + offset, size,
                       nullptr, nullptr, 0))
      return {};
  }
  // Fold small ka/ke, vu and the iteration mark only if NLS left them
  // in katakana (including a vu composed from halfwidth kana).
  for (auto& ch : result) {
    if (ch == L'ヵ' || ch == L'ヶ' || ch == L'ヴ' || ch == L'ヽ')
      ch = static_cast<wchar_t>(ch - 0x60);
  }
  return result;
}

bool ExcludedTag(uint8_t tag) {
  return tag == kEnglishCandidateTag || tag == static_cast<uint8_t>(core::CandidateTag::Kaomoji);
}

std::wstring PhoneticValue(const CommitReading& part) {
  const auto& field = part.candidate;
  if (field.reading.empty() || field.source == "emoji" || field.source == "symbol" ||
      ExcludedTag(field.tag) ||
      std::any_of(field.segments.begin(), field.segments.end(),
                  [](const auto& segment) { return segment.tag == kEnglishCandidateTag; }))
    return {};
  const auto reading = FoldKana(Utf8ToWide(field.reading));
  if (!std::any_of(reading.begin(), reading.end(), [](wchar_t ch) {
        return (ch >= L'ぁ' && ch <= L'ゖ') || (ch >= L'ァ' && ch <= L'ヺ');
      }))
    return {};
  if (field.source == "heuristic" && FoldKana(Utf8ToWide(field.surface)) != reading) return {};
  // F8 substitutes fullwidth katakana when there is no halfwidth form.
  // A phonetic property keeps those characters in their original script.
  const std::string text = field.reading + part.suffix;
  std::string result;
  size_t begin = 0;
  for (size_t offset = 0; offset < text.size();) {
    const size_t start = offset;
    char32_t ch = 0;
    if (!core::DecodeNextUtf8(text, offset, ch)) return {};
    if (ch != U'ゎ' && ch != U'ゐ' && ch != U'ゑ' && ch != U'ゕ' && ch != U'ゖ') continue;
    result += core::BuildCommitForm(std::string_view(text).substr(begin, start - begin),
                                    core::CommitForm::HalfwidthKatakana);
    result.append(text, start, offset - start);
    begin = offset;
  }
  result += core::BuildCommitForm(std::string_view(text).substr(begin),
                                  core::CommitForm::HalfwidthKatakana);
  return Utf8ToWide(result);
}

CommitReading PlainReading(const std::string& surface, const std::string& reading) {
  CommitReading part;
  part.candidate.surface = surface;
  part.candidate.reading = reading;
  return part;
}

std::vector<CommitReading> LiveReadings(const std::vector<ipc::LiveSegment>& segments,
                                        const std::string& surface, const std::string& reading,
                                        bool automatic = false) {
  // The request asked for punctuation. Only the returned segments tell
  // whether a mark was inserted and which part of the surface it occupies.
  if (automatic) {
    if (segments.empty()) return {};
    std::string_view remaining = surface;
    for (const auto& segment : segments) {
      if (!remaining.starts_with(segment.surface)) return {};
      remaining.remove_prefix(segment.surface.size());
    }
    if (!remaining.empty()) return {};
  }
  auto whole = PlainReading(surface, reading);
  whole.candidate.segments = segments;
  if (std::none_of(segments.begin(), segments.end(),
                   [](const auto& segment) { return segment.auto_punctuation; })) {
    return {std::move(whole)};
  }
  std::vector<CommitReading> parts;
  for (const auto& segment : segments) {
    if (segment.tag == kEnglishCandidateTag) return {};
    auto part = PlainReading(segment.surface, segment.auto_punctuation ? "" : segment.reading);
    if (!parts.empty() && !part.candidate.reading.empty() &&
        !parts.back().candidate.reading.empty()) {
      parts.back().candidate.surface += segment.surface;
      parts.back().candidate.reading += segment.reading;
    } else {
      parts.push_back(std::move(part));
    }
  }
  return parts;
}
}  // namespace

std::vector<ReadingSpan> CommitReadingSpans(const std::vector<CommitReading>& parts, LONG length) {
  std::vector<ReadingSpan> spans;
  if (length <= 0 || parts.empty()) return spans;
  LONG offset = 0;
  bool aligned = true;
  for (const auto& part : parts) {
    const auto width = Utf8ToWide(part.candidate.surface + part.suffix).size();
    if (!width || width > static_cast<size_t>(length - offset)) aligned = false;
    auto value = PhoneticValue(part);
    if (!value.empty()) spans.push_back({offset, static_cast<LONG>(width), std::move(value)});
    if (aligned) offset += static_cast<LONG>(width);
  }
  if (aligned && offset == length) return spans;
  if (spans.size() != parts.size()) return {};
  std::wstring joined;
  for (const auto& span : spans) joined += span.value;
  return {{0, length, std::move(joined)}};
}

namespace {
void ReadingWarning(const char* reason) noexcept {
  try {
    RuntimeLog(logging::RuntimeLogLevel::Warn, "commit_reading_failed",
               {{"reason", SafeLogText(reason)}});
  } catch (...) {
  }
}

void ApplyReadingProperty(ITfContext* context, TfEditCookie cookie, ITfRange* range,
                          const std::vector<CommitReading>* parts, LONG length) noexcept {
  try {
    const auto spans = parts ? CommitReadingSpans(*parts, length) : std::vector<ReadingSpan>{};
    if (parts && spans.empty()) return;
    Microsoft::WRL::ComPtr<ITfProperty> property;
    if (FAILED(context->GetProperty(GUID_PROP_READING, property.GetAddressOf())) || !property)
      return ReadingWarning("get_property");
    if (!parts) {
      if (FAILED(property->Clear(cookie, range))) ReadingWarning("clear");
      return;
    }
    for (const auto& span : spans) {
      Microsoft::WRL::ComPtr<ITfRange> slice;
      LONG shifted = 0;
      LONG beyond = 0;
      if (FAILED(range->Clone(slice.GetAddressOf())) || !slice ||
          FAILED(slice->Collapse(cookie, TF_ANCHOR_START)) ||
          FAILED(slice->ShiftEnd(cookie, span.start + span.length, &shifted, nullptr)) ||
          shifted != span.start + span.length ||
          FAILED(slice->CompareEnd(cookie, range, TF_ANCHOR_END, &beyond)) || beyond > 0 ||
          (span.start && (FAILED(slice->ShiftStart(cookie, span.start, &shifted, nullptr)) ||
                          shifted != span.start))) {
        ReadingWarning("range");
        continue;
      }
      VARIANT value{};
      value.vt = VT_BSTR;
      value.bstrVal = SysAllocStringLen(span.value.data(), static_cast<UINT>(span.value.size()));
      if (!value.bstrVal) {
        ReadingWarning("allocate");
        continue;
      }
      const HRESULT hr = property->SetValue(cookie, slice.Get(), &value);
      SysFreeString(value.bstrVal);
      if (FAILED(hr)) ReadingWarning("set_value");
    }
  } catch (...) {
    ReadingWarning("exception");
  }
}
}  // namespace

#ifdef _DEBUG
#define AZOOKEY_ASSERT_UI_THREAD() ui_thread_affinity_.BindOrAssertCurrentThread()
#define AZOOKEY_BIND_IPC_THREAD() ipc_thread_affinity_.BindToCurrentThread()
#define AZOOKEY_ASSERT_IPC_THREAD() ipc_thread_affinity_.AssertCurrentThread()
#else
#define AZOOKEY_ASSERT_UI_THREAD() ((void)0)
#define AZOOKEY_BIND_IPC_THREAD() ((void)0)
#define AZOOKEY_ASSERT_IPC_THREAD() ((void)0)
#endif

#ifdef AZOOKEY_TSF_TESTING
namespace testing {

void FailNextComBoundaryAllocationForTest() { g_com_boundary_allocation_failures.store(1); }

void ClearComBoundaryAllocationFailureForTest() { g_com_boundary_allocation_failures.store(0); }

bool ConsumeComBoundaryAllocationFailureForTest() {
  int remaining = g_com_boundary_allocation_failures.load();
  while (remaining > 0) {
    if (g_com_boundary_allocation_failures.compare_exchange_weak(remaining, remaining - 1)) {
      return true;
    }
  }
  return false;
}

void SetDebugWindowKeyEnabledForTest(std::optional<bool> enabled) {
  g_debug_window_key_enabled_for_test = enabled;
}

void SetProofreadEnabledForTest(std::optional<bool> enabled) {
  g_proofread_enabled_for_test = enabled;
}

void SetSettingsMenuWritableForTest(std::optional<bool> writable) {
  g_settings_menu_writable_for_test = writable;
}

void SetProofreadClientVerifierForTest(ProofreadSessionServer::ClientVerifier verifier) {
  g_proofread_client_verifier_for_test = verifier;
}

void SetProofreadIdleTimeoutForTest(std::optional<std::chrono::milliseconds> timeout) {
  g_proofread_idle_timeout_for_test = timeout;
}

void FailNextPendingCommitObservationForTest() { g_pending_commit_observation_failures.store(1); }

void ClearPendingCommitObservationFailureForTest() {
  g_pending_commit_observation_failures.store(0);
}

bool ConsumePendingCommitObservationFailureForTest() {
  int remaining = g_pending_commit_observation_failures.load();
  while (remaining > 0) {
    if (g_pending_commit_observation_failures.compare_exchange_weak(remaining, remaining - 1)) {
      return true;
    }
  }
  return false;
}

bool IsExpectedIpcResponseForTest(const ipc::Envelope& response, uint64_t expected_request_id,
                                  ipc::MessageType expected_type) {
  return IsExpectedIpcResponse(response, expected_request_id, expected_type);
}

bool IsFreshQueryResultForTest(bool has_newer_request, uint64_t pending_request_id,
                               uint64_t response_request_id) {
  return IsFreshQueryResult(has_newer_request, pending_request_id, response_request_id);
}

std::optional<WCHAR> TranslateOemCompositionCharacterUsingWin32ForTest(WPARAM virtual_key,
                                                                       LPARAM key_data) {
  return TranslateOemCompositionCharacter(virtual_key, key_data);
}

void SetTranslateOemCompositionCharacterForTest(
    TranslateOemCompositionCharacterFnForTest translate_character) {
  g_translate_oem_composition_character =
      translate_character ? translate_character : &TranslateOemCompositionCharacter;
}

void ClearTranslateOemCompositionCharacterForTest() {
  g_translate_oem_composition_character = &TranslateOemCompositionCharacter;
}

void SetTranslateBracketCharacterForTest(TranslateOemCompositionCharacterFnForTest translate) {
  g_translate_bracket_character = translate;
}

void ClearTranslateBracketCharacterForTest() {
  g_translate_bracket_character = &TranslateKeyboardCharacter;
}

void SetTranslateCustomRomajiCharacterForTest(TranslateOemCompositionCharacterFnForTest translate) {
  g_translate_custom_romaji_character = translate ? translate : &TranslateKeyboardCharacter;
}

void ClearTranslateCustomRomajiCharacterForTest() {
  g_translate_custom_romaji_character = &TranslateKeyboardCharacter;
}

void SetMapVirtualKeyToScanCodeForTest(MapVirtualKeyToScanCodeFnForTest map) {
  g_map_virtual_key_to_scan_code = map;
}

void SetKeyStateHooksForTest(const KeyStateHooksForTest* hooks) {
  g_key_state_hooks.store(hooks, std::memory_order_release);
}

std::optional<char> TranslateAsciiDecimalDigitUsingWin32ForTest(WPARAM virtual_key,
                                                                LPARAM key_data) {
  return TranslateAsciiDecimalDigit(virtual_key, key_data);
}

void SetTranslateAsciiDecimalDigitForTest(TranslateAsciiDecimalDigitFnForTest translate_digit) {
  g_translate_ascii_decimal_digit = translate_digit ? translate_digit : &TranslateAsciiDecimalDigit;
}

void ClearTranslateAsciiDecimalDigitForTest() {
  g_translate_ascii_decimal_digit = &TranslateAsciiDecimalDigit;
}

void SetCaretWin32ApiForTest(
    GetGuiThreadInfoFnForTest get_gui_thread_info, ClientToScreenFnForTest client_to_screen,
    GetPhysicalCursorPosFnForTest get_physical_cursor_pos,
    LogicalToPhysicalPointForPerMonitorDpiFnForTest logical_to_physical_point,
    GetMonitorScalePercentFnForTest get_monitor_scale_percent) {
  g_caret_win32_api = {get_gui_thread_info, client_to_screen, get_physical_cursor_pos,
                       logical_to_physical_point, get_monitor_scale_percent};
}

void ClearCaretWin32ApiForTest() { g_caret_win32_api = DefaultCaretWin32Api(); }

CaretAnchorForTest ResolveCaretAnchorForTest(const RECT* text_ext_rect, HWND text_extent_window) {
  const CaretAnchor anchor = ResolveCurrentCaretAnchor(text_ext_rect, text_extent_window);
  return {anchor.point, anchor.valid};
}

}  // namespace testing
#endif

std::optional<std::string> PredictionReadingSuffix(std::string_view kana,
                                                   const ipc::CandidateField& candidate) {
  const std::string_view reading = candidate.reading;
  if (kana.empty() || reading.size() <= kana.size() || reading.substr(0, kana.size()) != kana)
    return std::nullopt;
  return std::string(reading.substr(kana.size()));
}

std::vector<ipc::CandidateField> FilterAcceptablePredictions(
    std::string_view kana, std::vector<ipc::CandidateField> candidates) {
  candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                  [kana](const auto& item) {
                                    return !PredictionReadingSuffix(kana, item).has_value();
                                  }),
                   candidates.end());
  if (candidates.size() > 5) candidates.resize(5);
  return candidates;
}

namespace {

std::string PredictionLogReasonName(PredictionLogReason reason) {
  switch (reason) {
    case PredictionLogReason::Disabled:
      return "disabled";
    case PredictionLogReason::AppProfileDisabled:
      return "app_profile_disabled";
    case PredictionLogReason::NotAllowed:
      return "not_allowed";
    case PredictionLogReason::NoContext:
      return "no_context";
    case PredictionLogReason::KeyboardClosed:
      return "keyboard_closed";
    case PredictionLogReason::AlphanumericMode:
      return "alphanumeric_mode";
    case PredictionLogReason::CandidateWindow:
      return "candidate_window";
    case PredictionLogReason::NotComposing:
      return "not_composing";
    case PredictionLogReason::SecureInput:
      return "secure_input";
    case PredictionLogReason::ThreadFocusLost:
      return "thread_focus_lost";
    case PredictionLogReason::Queued:
      return "queued";
    case PredictionLogReason::HostUnsupported:
      return "host_unsupported";
    case PredictionLogReason::ResponseDropped:
      return "response_dropped";
    case PredictionLogReason::StaleReading:
      return "stale_reading";
    case PredictionLogReason::StaleContext:
      return "stale_context";
    case PredictionLogReason::StaleGeneration:
      return "stale_generation";
    case PredictionLogReason::NoAcceptablePrediction:
      return "no_acceptable_prediction";
    case PredictionLogReason::WindowCreateFailed:
      return "window_create_failed";
    case PredictionLogReason::WindowShowFailed:
      return "window_show_failed";
    case PredictionLogReason::Shown:
      return "shown";
  }
  return "unknown";
}

}  // namespace

TextService::EtwRegistration::EtwRegistration() noexcept { core::EtwLogger::Register(); }
TextService::EtwRegistration::~EtwRegistration() noexcept { core::EtwLogger::Unregister(); }

TextService::TextService() : ipc_client_id_(CreateIpcClientId()) {
  key_path_logging_ = LoggingRequested("AZOOKEY_LOG_KEYS");
  // DEV-2353: which process this TIP serves and whether its keys leave key_path
  // records. An app that hands a new launch to a process already running keeps
  // that process's environment, so its keys may log no key path at all.
  try {
    if (TipRuntimeLogger().enabled()) {
      if (LoggingRequested("AZOOKEY_LOG_STATE")) state_log_ = std::make_unique<StateLog>();
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "tip_created",
                 {{"process_id", static_cast<uint64_t>(GetCurrentProcessId())},
                  {"thread_id", static_cast<uint64_t>(GetCurrentThreadId())},
                  {"key_path_logging", key_path_logging_},
                  {"state_logging", state_log_ != nullptr}});
    }
  } catch (...) {
  }
  ipc_client_.SetRuntimeLogger(&TipRuntimeLogger());
  ipc_client_.SetTraceClientId(TraceGuid(ipc_client_id_));
  candidate_ui_.SetBeginObserver(&LogCandidateUiBegin, nullptr);
  if (state_log_)
    candidate_ui_.SetStateObserver(
        [](void* owner) noexcept { static_cast<TextService*>(owner)->LogState(); }, this);
  const auto on_behavior = [this](CandidateListBehavior behavior, int idx) {
    return OnCandidateListBehavior(behavior, idx);
  };
  candidate_ui_.SetOnBehavior(on_behavior, static_cast<ITfTextInputProcessorEx*>(this));
  if (ipc_client_id_.empty()) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_client_id_fallback");
  }
}

TextService::~TextService() {
  AZOOKEY_ASSERT_UI_THREAD();
  ClearPrediction();
  // Before the IPC members it signals: the watcher holds a callback bound to
  // this object, and a release that skips Deactivate would otherwise leave it
  // running against members already destroyed.
  local_settings_.Stop();
  StopIpcWorker();
  ClearCommitContext();
  UnadviseCompositionMouseSink();
}

STDMETHODIMP TextService::QueryInterface(REFIID riid, void** ppvObj) {
  if (!ppvObj) return E_POINTER;
  *ppvObj = nullptr;
  if (riid == IID_IUnknown || riid == IID_ITfTextInputProcessor ||
      riid == IID_ITfTextInputProcessorEx) {
    *ppvObj = static_cast<ITfTextInputProcessorEx*>(this);
  } else if (riid == IID_ITfKeyEventSink) {
    *ppvObj = static_cast<ITfKeyEventSink*>(this);
  } else if (riid == IID_ITfThreadMgrEventSink) {
    *ppvObj = static_cast<ITfThreadMgrEventSink*>(this);
  } else if (riid == IID_ITfThreadFocusSink) {
    *ppvObj = static_cast<ITfThreadFocusSink*>(this);
  } else if (riid == IID_ITfTextEditSink) {
    *ppvObj = static_cast<ITfTextEditSink*>(this);
  } else if (riid == IID_ITfCompartmentEventSink) {
    *ppvObj = static_cast<ITfCompartmentEventSink*>(this);
  } else if (riid == IID_ITfFunctionProvider) {
    *ppvObj = static_cast<ITfFunctionProvider*>(this);
  } else if (riid == IID_ITfCompositionSink) {
    *ppvObj = static_cast<ITfCompositionSink*>(this);
  } else if (riid == IID_ITfDisplayAttributeProvider) {
    *ppvObj = static_cast<ITfDisplayAttributeProvider*>(this);
  } else if (riid == IID_ITfMouseSink) {
    *ppvObj = static_cast<ITfMouseSink*>(this);
  } else if (riid == IID_ITfFnConfigure || riid == IID_ITfFunction) {
    *ppvObj = static_cast<ITfFnConfigure*>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

STDMETHODIMP_(ULONG) TextService::AddRef() {
  return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
}
STDMETHODIMP_(ULONG) TextService::Release() {
  const auto c = static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  if (c == 0) delete this;
  return c;
}

STDMETHODIMP TextService::GetType(GUID* type) {
  if (!type) return E_INVALIDARG;
  *type = kTextServiceClsid;
  return S_OK;
}

STDMETHODIMP TextService::GetDescription(BSTR* description) {
  if (!description) return E_INVALIDARG;
  *description = SysAllocString(L"azooKey");
  return *description ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP TextService::GetFunction(REFGUID group, REFIID iid, IUnknown** function) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!function) return E_INVALIDARG;
  *function = nullptr;
  if (group != GUID_NULL || (iid != IID_ITfFnReconversion && iid != IID_ITfFunction))
    return E_NOINTERFACE;
  try {
    AddRef();
    auto owner =
        std::shared_ptr<TextService>(this, [](TextService* service) { service->Release(); });
    auto* reconversion = new (std::nothrow)
        ReconversionFunction(client_id_, [owner](ITfRange* range, const std::wstring& surface,
                                                 std::vector<std::wstring>& candidates) {
          ITfContext* context = nullptr;
          if (FAILED(range->GetContext(&context)) || !context) return TF_E_NOCONVERSION;
          const bool secure = owner->ResolvePrivacy(context, false).secure;
          if (!secure) {
            std::lock_guard<std::mutex> lock(owner->candidates_mtx_);
            if (SameComIdentity(context, owner->reconversion_cache_context_) &&
                surface == owner->reconversion_cache_surface_ &&
                !owner->reconversion_cache_candidates_.empty())
              candidates = owner->reconversion_cache_candidates_;
          }
          const bool focused = SameComIdentity(context, owner->text_edit_context_);
          const bool cached = !candidates.empty();
          // An unfocused context cannot host the azooKey candidate UI, so it
          // receives the cached list for the application's own UI.
          if (cached && !focused) {
            auto* verifier = new (std::nothrow) ReconversionFunction(owner->client_id_, {});
            if (!verifier) {
              context->Release();
              return E_OUTOFMEMORY;
            }
            ITfRange* selected = nullptr;
            std::wstring selected_surface;
            const HRESULT match_hr =
                verifier->CaptureSelection(context, &selected, selected_surface, range);
            verifier->Release();
            if (selected) selected->Release();
            context->Release();
            const bool verified = match_hr == S_OK && selected_surface == surface;
            LogReconversion("provider", verified ? "cache_hit" : "cache_selection_changed",
                            match_hr, candidates.size());
            return verified ? S_OK : TF_E_NOCONVERSION;
          }
          // The focused context selects through the azooKey candidate UI: cached
          // candidates open it now, otherwise it opens when the Host replies. The
          // application gets only the original text, so its Reconvert never
          // replaces the selection with a candidate the user did not choose.
          const HRESULT start_hr =
              secure || !focused ? S_FALSE
                                 : owner->StartSelectionReconversion(context, &surface, range);
          context->Release();
          std::string_view reason = "start_failed";
          if (secure) {
            reason = "secure";
          } else if (!focused) {
            reason = "not_focused_context";
          } else if (start_hr == S_OK) {
            reason = cached ? "cached_ui" : "pending_original";
          }
          LogReconversion("provider", reason, start_hr);
          if (start_hr != S_OK) return TF_E_NOCONVERSION;
          candidates.assign(1, surface);
          return S_OK;
        });
    if (!reconversion) return E_OUTOFMEMORY;
    LogReconversion("get_function", "ok");
    const HRESULT hr = reconversion->QueryInterface(iid, reinterpret_cast<void**>(function));
    reconversion->Release();
    return hr;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::GetFunction", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::GetFunction", E_FAIL);
    return E_FAIL;
  }
}

HRESULT TextService::AdviseFunctionProvider() {
  if (!thread_mgr_) return E_UNEXPECTED;
  ITfSourceSingle* source = nullptr;
  const HRESULT query =
      thread_mgr_->QueryInterface(IID_ITfSourceSingle, reinterpret_cast<void**>(&source));
  if (FAILED(query) || !source) return FAILED(query) ? query : E_NOINTERFACE;
  const HRESULT hr = source->AdviseSingleSink(client_id_, IID_ITfFunctionProvider,
                                              static_cast<ITfFunctionProvider*>(this));
  source->Release();
  if (SUCCEEDED(hr)) function_provider_advised_ = true;
  return hr;
}

HRESULT TextService::UnadviseFunctionProvider() {
  if (!function_provider_advised_) return S_OK;
  function_provider_advised_ = false;
  if (!thread_mgr_) return E_UNEXPECTED;
  ITfSourceSingle* source = nullptr;
  const HRESULT query =
      thread_mgr_->QueryInterface(IID_ITfSourceSingle, reinterpret_cast<void**>(&source));
  if (FAILED(query) || !source) return FAILED(query) ? query : E_NOINTERFACE;
  const HRESULT hr = source->UnadviseSingleSink(client_id_, IID_ITfFunctionProvider);
  source->Release();
  return hr;
}

STDMETHODIMP TextService::Activate(ITfThreadMgr* ptim, TfClientId tid) {
  AZOOKEY_ASSERT_UI_THREAD();
  return ActivateEx(ptim, tid, 0);
}

STDMETHODIMP TextService::ActivateEx(ITfThreadMgr* ptim, TfClientId tid, DWORD dwFlags) try {
  AZOOKEY_ASSERT_UI_THREAD();
  // dwFlags does not officially enumerate the UIElement bit, so UI-less state
  // is taken from ITfThreadMgrEx::GetActiveFlags instead (spec §2.10).
  UNREFERENCED_PARAMETER(dwFlags);
  if (!ptim) return E_INVALIDARG;
  if (thread_mgr_) return E_UNEXPECTED;

  keyboard_open_ = true;
  NoteDoubleTapKeysUnseen();
  thread_mgr_ = ptim;
  client_id_ = tid;
  thread_mgr_->AddRef();

  // Detect UI-less mode (Windows 11 / Office). ITfThreadMgrEx may be absent on
  // older hosts; default to false and treat any failure as "not UI-less".
  ui_less_mode_ = false;
  immersive_mode_ = false;
  {
    ITfThreadMgrEx* thread_mgr_ex = nullptr;
    if (SUCCEEDED(thread_mgr_->QueryInterface(IID_ITfThreadMgrEx,
                                              reinterpret_cast<void**>(&thread_mgr_ex))) &&
        thread_mgr_ex) {
      DWORD active_flags = 0;
      if (SUCCEEDED(thread_mgr_ex->GetActiveFlags(&active_flags))) {
        ui_less_mode_ = (active_flags & TF_TMF_UIELEMENTENABLEDONLY) != 0;
        immersive_mode_ = (active_flags & TF_TMF_IMMERSIVEMODE) != 0;
      }
      thread_mgr_ex->Release();
    }
  }
  candidate_ui_.SetUiLessMode(ui_less_mode_);

#ifdef AZOOKEY_TSF_TESTING
  if (testing::ConsumeComBoundaryAllocationFailureForTest()) throw std::bad_alloc();
#endif

  HRESULT hr = AdviseTextServiceSinks();
  if (FAILED(hr)) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Error, "tsf_sink_advise_failed",
               {{"error_code", SafeLogText("business")}});
    azookey::core::EtwLogger::LogError(azookey::core::EtwModule::Tip,
                                       azookey::core::EtwErrorCode::Business, hr);
    UnadviseTextServiceSinks();
    thread_mgr_->Release();
    thread_mgr_ = nullptr;
    client_id_ = TF_CLIENTID_NULL;
    keyboard_open_ = true;
    return hr;
  }

  hr = AdviseKeyboardOpenCompartment();
  if (FAILED(hr)) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Error, "keyboard_open_compartment_advise_failed",
               {{"error_code", SafeLogText("business")}});
    azookey::core::EtwLogger::LogError(azookey::core::EtwModule::Tip,
                                       azookey::core::EtwErrorCode::Business, hr);
    UnadviseKeyboardOpenCompartment();
    UnadviseTextServiceSinks();
    thread_mgr_->Release();
    thread_mgr_ = nullptr;
    client_id_ = TF_CLIENTID_NULL;
    keyboard_open_ = true;
    return hr;
  }

  // The input indicator's mode icon (spec §4.5). Hosts without a language bar
  // item manager get none; the TIP works the same without it.
  hr = input_mode_langbar_.Add(thread_mgr_, kTextServiceClsid,
                               ResolveInputModeIndicator(keyboard_open_, alnum_mode_),
                               [this](TfLBIClick click, POINT point, const RECT* area) {
                                 // The click can commit and close; keep the service alive whatever
                                 // the host does with the TIP meanwhile.
                                 AddRef();
                                 struct Hold {
                                   TextService* service;
                                   ~Hold() { service->Release(); }
                                 } hold{this};
                                 OnInputModeLangBarClick(click, point, area);
                               });
  if (FAILED(hr) && hr != E_NOINTERFACE)
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "langbar_item_add_failed");

  hr = AdviseFunctionProvider();
  if (FAILED(hr)) {
    // The function provider enables the application's reconversion menu.
    // Key-driven reconversion and ordinary typing still work without it.
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "tsf_function_provider_unavailable");
  }

  candidate_ui_.Create();
  candidate_ui_.SetOnClick([this](int idx) { OnCandidateClicked(idx); });
  candidate_ui_.SetOnCandidatesReady(&TextService::OnCandidatesReady, this);
  candidate_ui_.SetOnRetry([this] { RetryModelFromUi(); });
  candidate_ui_.SetOnPredictionClick([this](int index) {
    try {
      if (active_context_) (void)AcceptPrediction(active_context_, static_cast<size_t>(index));
    } catch (...) {
      ClearPrediction();
    }
  });

  StartIpcWorker();
  // Activation can happen while a document already has focus (for example,
  // switching IMEs in place). Its selection will not necessarily change again.
  ITfDocumentMgr* focused_document = nullptr;
  if (SUCCEEDED(thread_mgr_->GetFocus(&focused_document)) && focused_document) {
    // Activation already opened the keyboard; record the document so a restore
    // of its input context right after activation is undone once as well.
    ApplyInitialKeyboardOpenOnFocus(focused_document);
    // M67: its field is read from the candidates ready message posted below.
    MarkInputScopeFieldOnActivation(focused_document);
    ITfContext* focused_context = nullptr;
    if (SUCCEEDED(focused_document->GetTop(&focused_context)) && focused_context) {
      AdviseTextEditSink(focused_context);
      reconversion_prefetch_pending_ = true;
      candidate_ui_.PostCandidatesReady();
      focused_context->Release();
    }
    focused_document->Release();
  }
  try {
    if (const auto local = core::GetLocalAppDataDirectory()) {
      local_settings_.SetOnChanged([this] {
        RequestHostOptionRefresh();
        prediction_settings_changed_.store(true, std::memory_order_release);
        candidate_ui_.PostCandidatesReady();
      });
      settings_path_ = *local / "azooKey" / "config" / "settings.json";
      local_settings_.Start(settings_path_);
    }
  } catch (...) {
    // Local settings are optional; allocation/path failures leave defaults.
  }
  core::EtwGuid profile{};
  std::memcpy(profile.data(), &kTextServiceProfileGuid, sizeof(kTextServiceProfileGuid));
  core::EtwLogger::LogActivate(client_id_, profile);
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::ActivateEx", E_OUTOFMEMORY);
  (void)Deactivate();
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::ActivateEx", E_FAIL);
  (void)Deactivate();
  return E_FAIL;
}

STDMETHODIMP TextService::Deactivate() try {
  AZOOKEY_ASSERT_UI_THREAD();
  ++activation_epoch_;
  EndProofreadPress();
  InvalidateCandidateExposure();
  ResetTypoTracking();
  // The forget record never crosses a focus or activation (legacy-parity-spec §7.2),
  // nor does the commit undo (commit-undo-spec §4.2, §7).
  last_learned_commit_pairs_.clear();
  DropCommitUndoTarget("deactivate");
  pending_undo_correction_.reset();
  core::EtwLogger::LogDeactivate(client_id_);
  local_settings_.Stop();
  if (FAILED(input_mode_langbar_.Remove()))
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "langbar_item_remove_failed");
  HRESULT result = UnadviseFunctionProvider();
  const HRESULT keyboard_result = UnadviseKeyboardOpenCompartment();
  if (SUCCEEDED(result)) result = keyboard_result;
  const HRESULT sink_result = UnadviseTextServiceSinks();
  if (SUCCEEDED(result)) result = sink_result;
  // The prompt window and its request end with the activation (M16). An active
  // window gives the focus back as it is destroyed, and msctf tells the
  // thread-manager sink before DestroyWindow returns, so it goes only after
  // the sinks are unadvised (DEV-2084). The input left in its prompt field goes
  // first: the host would end it with the window, and the cleanup below would
  // write it back to the application (DEV-2721).
  DiscardPromptInput();
  CancelMagicConversion();
  // M67: the mode a field chose does not outlive the activation that chose it;
  // an IME that is off restores nothing (app-profile-spec §13.4).
  if (keyboard_open_ && input_scope_field_.restore_alnum)
    alnum_mode_ = *input_scope_field_.restore_alnum;
  input_scope_field_ = {};
  // The next activation reports its first field even when the kind is the same.
  input_scope_field_logged_.clear();
  keyboard_open_ = true;
  ClearKeyboardOpenTracking();

  StopIpcWorker();

  UnadviseTextEditSink();
  ClearPrediction();
  debug_window_.Destroy();
  prediction_logged_reasons_.store(0, std::memory_order_relaxed);
  ClearReconversionState();
  if (reconversion_cache_context_) {
    reconversion_cache_context_->Release();
    reconversion_cache_context_ = nullptr;
  }

  CleanupForLifecycleLoss(active_context_, /*release_active_context=*/false,
                          LifecycleCleanupFailurePolicy::ReleaseComposition);
  replaying_window_keys_.clear();
  // An application that gave no lock until now keeps the composition: it is
  // not the TIP's to end any more, and its text is as it was.
  proofread_mark_.reset();
  proofread_mark_ending_.reset();
  carried_from_contexts_.clear();
  ReleaseCarriedOrigin();
  // Idempotent: also breaks the tracker <-> sink cycle if cleanup kept a composition.
  UnadviseCompositionMouseSink();
  candidate_ui_.Destroy();
  punctuation_timer_.Destroy();
  first_key_hold_timer_.Destroy();

  if (active_context_) {
    active_context_->Release();
    active_context_ = nullptr;
  }
  if (thread_mgr_) {
    thread_mgr_->Release();
    thread_mgr_ = nullptr;
  }
  client_id_ = TF_CLIENTID_NULL;
  return result;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::Deactivate", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::Deactivate", E_FAIL);
  return E_FAIL;
}

HRESULT TextService::AdviseTextServiceSinks() {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!thread_mgr_) return E_UNEXPECTED;

  ITfKeystrokeMgr* key_mgr = nullptr;
  HRESULT hr = thread_mgr_->QueryInterface(IID_ITfKeystrokeMgr, reinterpret_cast<void**>(&key_mgr));
  if (FAILED(hr) || !key_mgr) return FAILED(hr) ? hr : E_NOINTERFACE;

  hr = key_mgr->AdviseKeyEventSink(client_id_, this, TRUE);
  key_mgr->Release();
  if (FAILED(hr)) return hr;
  key_event_sink_advised_ = true;
  // F10 arrives as WM_SYSKEYDOWN, which some hosts never route to the key
  // event sink. Best effort: without it OnKeyDown still toggles.
  RegisterDebugPreservedKey();

  ITfSource* source = nullptr;
  hr = thread_mgr_->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source));
  if (FAILED(hr) || !source) return FAILED(hr) ? hr : E_NOINTERFACE;

  hr = source->AdviseSink(IID_ITfThreadMgrEventSink, static_cast<ITfThreadMgrEventSink*>(this),
                          &thread_mgr_sink_cookie_);
  if (FAILED(hr)) {
    source->Release();
    return hr;
  }
  // Best effort (DEV-2094): without it the prediction keeps the old behavior
  // when the focus leaves the thread.
  thread_focus_lost_ = false;
  if (FAILED(source->AdviseSink(IID_ITfThreadFocusSink, static_cast<ITfThreadFocusSink*>(this),
                                &thread_focus_sink_cookie_))) {
    thread_focus_sink_cookie_ = TF_INVALID_COOKIE;
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "thread_focus_sink_advise_failed");
  }
  source->Release();
  return S_OK;
}

HRESULT TextService::UnadviseTextServiceSinks() {
  AZOOKEY_ASSERT_UI_THREAD();
  HRESULT result = S_OK;

  if (thread_mgr_ && thread_mgr_sink_cookie_ != TF_INVALID_COOKIE) {
    ITfSource* source = nullptr;
    HRESULT hr = thread_mgr_->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source));
    if (SUCCEEDED(hr) && source) {
      hr = source->UnadviseSink(thread_mgr_sink_cookie_);
      source->Release();
    }
    if (FAILED(hr)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "thread_manager_sink_unadvise_failed");
      result = hr;
    } else {
      thread_mgr_sink_cookie_ = TF_INVALID_COOKIE;
    }
  }
  if (thread_mgr_ && thread_focus_sink_cookie_ != TF_INVALID_COOKIE) {
    ITfSource* source = nullptr;
    HRESULT hr = thread_mgr_->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source));
    if (SUCCEEDED(hr) && source) {
      hr = source->UnadviseSink(thread_focus_sink_cookie_);
      source->Release();
    }
    if (FAILED(hr)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "thread_focus_sink_unadvise_failed");
      result = hr;
    } else {
      thread_focus_sink_cookie_ = TF_INVALID_COOKIE;
    }
  }
  thread_focus_lost_ = false;

  UnregisterDebugPreservedKey();
  EndProofreadSession("deactivate");
  proofread_launcher_.Destroy();
  ReleaseProofreadRange();
  proofread_selection_.Reset();
  proofread_mark_text_.clear();
  if (thread_mgr_ && key_event_sink_advised_) {
    ITfKeystrokeMgr* key_mgr = nullptr;
    HRESULT hr =
        thread_mgr_->QueryInterface(IID_ITfKeystrokeMgr, reinterpret_cast<void**>(&key_mgr));
    if (SUCCEEDED(hr) && key_mgr) {
      hr = key_mgr->UnadviseKeyEventSink(client_id_);
      key_mgr->Release();
    }
    if (FAILED(hr)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "key_event_sink_unadvise_failed");
      if (SUCCEEDED(result)) result = hr;
    } else {
      key_event_sink_advised_ = false;
    }
  }

  return result;
}

std::string WideToUtf8(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                                      static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
  if (len <= 0) return {};
  std::string result(len, '\0');
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                             static_cast<int>(wide.size()), result.data(), len, nullptr, nullptr)
             ? result
             : std::string();
}

HRESULT TextService::AdviseKeyboardOpenCompartment() {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!thread_mgr_) return E_UNEXPECTED;

  ITfCompartmentMgr* manager = nullptr;
  HRESULT hr =
      thread_mgr_->QueryInterface(IID_ITfCompartmentMgr, reinterpret_cast<void**>(&manager));
  // Older hosts and test thread managers may not expose compartments. Keep
  // the historical open behavior when the interface is unavailable.
  if (hr == E_NOINTERFACE) return S_OK;
  if (FAILED(hr) || !manager) return FAILED(hr) ? hr : E_NOINTERFACE;

  hr = manager->GetCompartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, &keyboard_open_compartment_);
  manager->Release();
  if (FAILED(hr) || !keyboard_open_compartment_) return FAILED(hr) ? hr : E_UNEXPECTED;

  // Selecting azooKey starts in Japanese input, as Microsoft IME does: turn a
  // closed or unset compartment on before advising (spec §4.1). A refused
  // write does not fail activation; the value read below is followed instead.
  OpenKeyboardIfClosed("activate");

  // Read before advising; OnChange will handle subsequent changes.
  RefreshKeyboardOpen("activate");
  ITfSource* source = nullptr;
  hr = keyboard_open_compartment_->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source));
  if (FAILED(hr) || !source) return FAILED(hr) ? hr : E_NOINTERFACE;
  hr = source->AdviseSink(IID_ITfCompartmentEventSink, static_cast<ITfCompartmentEventSink*>(this),
                          &keyboard_open_sink_cookie_);
  source->Release();
  return hr;
}

HRESULT TextService::UnadviseKeyboardOpenCompartment() {
  AZOOKEY_ASSERT_UI_THREAD();
  HRESULT result = S_OK;
  if (keyboard_open_compartment_ && keyboard_open_sink_cookie_ != TF_INVALID_COOKIE) {
    ITfSource* source = nullptr;
    result = keyboard_open_compartment_->QueryInterface(IID_ITfSource,
                                                        reinterpret_cast<void**>(&source));
    if (SUCCEEDED(result) && source) {
      result = source->UnadviseSink(keyboard_open_sink_cookie_);
      source->Release();
    } else if (SUCCEEDED(result)) {
      result = E_NOINTERFACE;
    }
    if (FAILED(result)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
                 "keyboard_open_compartment_unadvise_failed");
    } else {
      keyboard_open_sink_cookie_ = TF_INVALID_COOKIE;
    }
  }
  if (keyboard_open_compartment_) {
    keyboard_open_compartment_->Release();
    keyboard_open_compartment_ = nullptr;
  }
  return result;
}

void TextService::OpenKeyboardIfClosed(std::string_view source) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!keyboard_open_compartment_ || client_id_ == TF_CLIENTID_NULL) return;
  VARIANT current;
  VariantInit(&current);
  const bool already_open = SUCCEEDED(keyboard_open_compartment_->GetValue(&current)) &&
                            current.vt == VT_I4 && current.lVal != 0;
  VariantClear(&current);
  LogKeyboardOpenState("keyboard_open_initial", source, keyboard_open_);
  if (already_open) return;
  VARIANT open;
  VariantInit(&open);
  open.vt = VT_I4;
  open.lVal = 1;
  const HRESULT set_hr = keyboard_open_compartment_->SetValue(client_id_, &open);
  if (FAILED(set_hr)) {
    try {
      RuntimeLog(
          azookey::logging::RuntimeLogLevel::Warn, "keyboard_open_compartment_set_failed",
          {{"error_code", SafeLogText("business")}, {"source", SafeLogText(std::string(source))}});
    } catch (...) {
      // Reached from OnSetFocus and ActivateEx; logging must not throw out of them.
    }
  }
}

void TextService::ApplyInitialKeyboardOpenOnFocus(ITfDocumentMgr* document_mgr) {
  AZOOKEY_ASSERT_UI_THREAD();
  focused_document_identity_ = ComIdentity(document_mgr);
  if (keyboard_open_pending_document_ != focused_document_identity_)
    keyboard_open_pending_document_ = nullptr;
  if (!focused_document_identity_) return;
  const bool first_focus =
      std::find(keyboard_open_seen_documents_.begin(), keyboard_open_seen_documents_.end(),
                focused_document_identity_) == keyboard_open_seen_documents_.end();
  LogKeyboardOpenState(first_focus ? "keyboard_open_focus_first" : "keyboard_open_focus",
                       "thread_focus", keyboard_open_);
  if (!first_focus) return;
  try {
    keyboard_open_seen_documents_.push_back(focused_document_identity_);
  } catch (const std::bad_alloc&) {
    // Untracked documents are treated as new again on their next focus.
  }
  // A new input context starts in Japanese input like a newly activated TIP.
  // Documents focused again keep whatever state the user left (spec §4.1).
  keyboard_open_pending_document_ = focused_document_identity_;
  keyboard_open_pending_deadline_ = std::chrono::steady_clock::now() + kInitialKeyboardOpenGrace;
  OpenKeyboardIfClosed("first_focus");
}

void TextService::ReopenIfInitialOpenWasUndone() {
  AZOOKEY_ASSERT_UI_THREAD();
  if (keyboard_open_ || !keyboard_open_pending_document_) return;
  const bool in_time = std::chrono::steady_clock::now() <= keyboard_open_pending_deadline_;
  const bool same_document = keyboard_open_pending_document_ == focused_document_identity_;
  // Reopen at most once per new document so the TIP never keeps fighting a
  // writer that closes the compartment on purpose.
  keyboard_open_pending_document_ = nullptr;
  if (!in_time || !same_document) return;
  OpenKeyboardIfClosed("reopen_after_restore");
}

// M67 (app-profile-spec §13.3, §13.4): one read of the field when its document
// gains focus, or right after the activation when it already had focus, and
// once more before the first key when that read failed. The
// M46 decision of the same probe decides first: a secure field never switches.
void TextService::EnterInputScopeField(ITfContext* context, std::string_view source,
                                       bool read_again_on_failure) {
  AZOOKEY_ASSERT_UI_THREAD();
  const bool first_read = source == "focus";
  const bool read_again = first_read || read_again_on_failure;
  // Input, or the user's switch, before a late read kept the entry too (§13.4).
  const bool entry_kept = !first_read && input_scope_field_.entry_kept;
  input_scope_field_ = {};
  const bool input_left =
      composition_ || committing_ || bracket_composition_ || HasInputToCommitBeforeClose();
  if (!context) {
    input_scope_field_.reprobe = read_again;
    input_scope_field_.entry_kept = read_again && (entry_kept || input_left);
    return;
  }
  // The decision only: applying it here would move M46 to the focus change.
  const auto privacy = EvaluatePrivacy(context, false);
  if (privacy.secure) {
    LogInputScopeFieldOnChange(InputScopeField::None, source);
    return;
  }
  if (privacy.scope_status == InputScopeProbeStatus::SessionFailed ||
      privacy.scope_status == InputScopeProbeStatus::NoContext) {
    input_scope_field_.reprobe = read_again;
    input_scope_field_.entry_kept = read_again && (entry_kept || input_left);
    if (!read_again) LogInputScopeFieldOnChange(InputScopeField::None, source);
    return;
  }
  auto& field = input_scope_field_;
  field.field = privacy.field;
  LogInputScopeFieldOnChange(field.field, source);
  if (field.field == InputScopeField::None || !InputScopeSwitchingEnabled()) return;
  field.applies = true;
  if (!StartsInAlphanumericMode(field.field)) return;
  // Switching would drop input still shown or carried, and switching once it
  // is gone would change the characters mid-word: the field keeps hiragana.
  if (entry_kept || input_left) return;
  field.reapply_on_open = true;
  if (!keyboard_open_) return;
  field.restore_alnum = alnum_mode_;
  if (!alnum_mode_) SwitchToAlphanumericForInputScope();
}

// §13.4 (DEV-2171): a document that already has focus when the TIP is
// activated is read once ActivateEx has returned, from the posted candidates
// ready message, so no edit session runs inside ActivateEx. A key before that
// read, or a read that fails, reads it before the first key without input.
void TextService::MarkInputScopeFieldOnActivation(ITfDocumentMgr* document_mgr) {
  input_scope_field_ = {};
  input_scope_field_.reprobe = true;
  input_scope_field_.read_after_activation = ComIdentity(document_mgr);
}

void TextService::ReadInputScopeFieldAfterActivation() {
  auto& field = input_scope_field_;
  const void* document = std::exchange(field.read_after_activation, nullptr);
  if (!document || !field.reprobe || !text_edit_context_) return;
  // Input typed meanwhile waits for the first key without input.
  if (composition_ || committing_ || bracket_composition_ || HasInputToCommitBeforeClose()) return;
  // A context pushed meanwhile may belong to another document; the first key
  // then reads the context it comes from.
  ITfDocumentMgr* owner = nullptr;
  const bool same_document = SUCCEEDED(text_edit_context_->GetDocumentMgr(&owner)) && owner &&
                             ComIdentity(owner) == document;
  if (owner) owner->Release();
  if (!same_document) return;
  EnterInputScopeField(text_edit_context_, "first_key", /*read_again_on_failure=*/true);
}

void TextService::ReprobeInputScopeFieldBeforeKey(ITfContext* context, WPARAM key) {
  if (!input_scope_field_.reprobe || !context) return;
  if (composition_ || committing_ || bracket_composition_ || HasInputToCommitBeforeClose()) {
    // The read waits for a key without input; the entry stays as it is now.
    input_scope_field_.entry_kept = true;
    return;
  }
  // The key itself is the user's switch, which the field keeps (§13.4): the
  // read must not switch first and have the key switch back.
  if (SwitchesInputModeByUser(key)) input_scope_field_.entry_kept = true;
  EnterInputScopeField(context, "first_key");
}

bool TextService::SwitchesInputModeByUser(WPARAM key) {
  const uint32_t modifiers = CurrentKeyModifiers();
  if (ClassifyOpenCloseKey(static_cast<uint32_t>(key), modifiers,
                           local_settings_.ConvertKeysActionSnapshot()) != OpenCloseKeyAction::None)
    return true;
  // With the IME off the alphanumeric key goes to the app and switches nothing.
  return keyboard_open_ &&
         IsActionKey(MapTipKey(key, modifiers, !preedit_kana_.empty() || romaji_.HasPending(),
                               candidate_ui_.IsShowing(), UnicodeInputActive()),
                     core::UserAction::ToggleAlnum);
}

void TextService::NoteUserInputModeSwitch() {
  input_scope_field_.reapply_on_open = false;
  // A field still waiting to be read keeps the user's choice when it is read.
  if (input_scope_field_.reprobe) input_scope_field_.entry_kept = true;
}

void TextService::RestoreInputModeAfterInputScopeField(std::optional<bool> alnum) {
  if (!alnum || !keyboard_open_ || alnum_mode_ == *alnum) return;
  // The alphanumeric mode holds no input; entering it would drop what is left.
  if (*alnum && (composition_ || committing_ || HasInputToCommitBeforeClose())) return;
  alnum_mode_ = *alnum;
  character_form_cycle_state_.reset();
  recent_character_form_commit_.reset();
  UpdateInputModeLangBar();
}

void TextService::ApplyInputScopeFieldAfterAutoOpen() {
  auto& field = input_scope_field_;
  if (!field.applies || !field.reapply_on_open || !StartsInAlphanumericMode(field.field) ||
      !InputScopeSwitchingEnabled())
    return;
  if (composition_ || committing_ || HasInputToCommitBeforeClose()) return;
  // Opening from off starts in hiragana (tsf-deep-integration-spec §4.2).
  if (!field.restore_alnum) field.restore_alnum = false;
  SwitchToAlphanumericForInputScope();
}

void TextService::SwitchToAlphanumericForInputScope() {
  alnum_mode_ = true;
  character_form_cycle_state_.reset();
  recent_character_form_commit_.reset();
  UpdateInputModeLangBar();
}

bool TextService::InputScopeSwitchingEnabled() {
  return core::InputScopeSwitchingEnabledForApp(local_settings_.Snapshot(), foreground_app_.Get(),
                                                WindowsAppNameEqual);
}

bool TextService::InputScopeSuppressesBrackets() {
  return input_scope_field_.applies && StartsInAlphanumericMode(input_scope_field_.field) &&
         InputScopeSwitchingEnabled();
}

TipDynamicPunctuationSettings TextService::EffectiveDynamicPunctuation() {
  auto settings = local_settings_.DynamicPunctuationSnapshot();
  if (settings.enabled && input_scope_field_.applies &&
      SuppressesAutoPunctuation(input_scope_field_.field) && InputScopeSwitchingEnabled())
    settings.enabled = false;
  return settings;
}

void TextService::LogInputScopeFieldOnChange(InputScopeField field,
                                             std::string_view source) noexcept {
  // A fixed word for the kind; never a scope value's field text.
  try {
    if (!TipRuntimeLogger().enabled()) return;
    const auto name = InputScopeFieldName(field);
    if (name == input_scope_field_logged_) return;
    input_scope_field_logged_ = name;
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "input_gate",
               {{"field_kind", SafeLogText(std::string(name))},
                {"source", SafeLogText(std::string(source))}});
  } catch (...) {
  }
}

void TextService::ClearKeyboardOpenTracking() {
  keyboard_open_seen_documents_.clear();
  focused_document_identity_ = nullptr;
  keyboard_open_pending_document_ = nullptr;
  key_passthrough_logged_state_ = -1;
}

void TextService::LogKeyPassthroughOnce(bool keyboard_disabled) noexcept {
  // One record per open/alphanumeric/disabled state, so the log never carries
  // the count or timing of keys typed while the IME is off.
  const int state = (keyboard_disabled ? 4 : 0) | (keyboard_open_ ? 2 : 0) | (alnum_mode_ ? 1 : 0);
  if (state == key_passthrough_logged_state_) return;
  key_passthrough_logged_state_ = state;
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_passthrough",
               {{"open", keyboard_open_},
                {"alnum_mode", alnum_mode_},
                {"keyboard_disabled", keyboard_disabled}});
  } catch (...) {
  }
}

bool TextService::KeyPathLogging() const noexcept {
  return key_path_logging_ && TipRuntimeLogger().enabled();
}

void TextService::LogKeyPath(std::string_view sink, ITfContext* context, WPARAM key,
                             BOOL eaten) noexcept {
  if (!KeyPathLogging()) return;
  try {
    std::string_view reason = "input";
    unsigned quiet_bit = 0;
    if (!eaten) {
      if (azookey::tsf::IsContextKeyboardDisabled(context)) {
        reason = "keyboard_disabled";
        quiet_bit = 1;
      } else if (!keyboard_open_) {
        reason = "closed";
        quiet_bit = 2;
      } else if (alnum_mode_) {
        reason = "alnum";
        quiet_bit = 4;
      } else {
        reason = "not_handled";
      }
    }
    // A secure field's keys, like keys typed while the IME is off, are not
    // ours to count or time: one record per document and reason, no lengths.
    if (!quiet_bit && secure_input_.load(std::memory_order_relaxed)) {
      reason = "secure";
      quiet_bit = 8;
    }
    if (quiet_bit) {
      if (!key_path_quiet_document_ || *key_path_quiet_document_ != focused_document_identity_) {
        key_path_quiet_document_ = focused_document_identity_;
        key_path_quiet_reasons_ = 0;
      }
      if (key_path_quiet_reasons_ & quiet_bit) return;
      key_path_quiet_reasons_ |= quiet_bit;
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path",
                 {{"sink", SafeLogText(std::string(sink))},
                  {"eaten", eaten != FALSE},
                  {"reason", SafeLogText(std::string(reason))},
                  {"once_per_document", true}});
      return;
    }
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path",
               {{"sink", SafeLogText(std::string(sink))},
                {"key_class", SafeLogText(std::string(KeyPathKeyClass(key)))},
                {"eaten", eaten != FALSE},
                {"reason", SafeLogText(std::string(reason))},
                {"active_context", SameComIdentity(context, active_context_)},
                {"composition", composition_ != nullptr},
                {"pending_length", KeyPathPendingLength(batch_raw_romaji_, preedit_kana_)}});
  } catch (...) {
  }
}

void TextService::LogKeyPathContext(std::string_view operation, ITfContext* context) noexcept {
  if (!KeyPathLogging()) return;
  try {
    if (secure_input_.load(std::memory_order_relaxed)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_context",
                 {{"operation", SafeLogText(std::string(operation))},
                  {"active_context", SameComIdentity(context, active_context_)},
                  {"secure", true}});
      return;
    }
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_context",
               {{"operation", SafeLogText(std::string(operation))},
                {"active_context", SameComIdentity(context, active_context_)},
                {"composition", composition_ != nullptr},
                {"pending_length", KeyPathPendingLength(batch_raw_romaji_, preedit_kana_)}});
  } catch (...) {
  }
}

// DEV-1927: how a held Enter began and ended, and what a commit session did.
// Only fixed words: never a key, its text or the reading.
void TextService::LogKeyPathHold(std::string_view operation, std::string_view route,
                                 std::string_view commit) noexcept {
  if (!KeyPathLogging() || secure_input_.load(std::memory_order_relaxed)) return;
  try {
    if (commit.empty()) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_hold",
                 {{"operation", SafeLogText(std::string(operation))},
                  {"route", SafeLogText(std::string(route))}});
      return;
    }
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_hold",
               {{"operation", SafeLogText(std::string(operation))},
                {"route", SafeLogText(std::string(route))},
                {"commit", SafeLogText(std::string(commit))}});
  } catch (...) {
  }
}

void TextService::LogKeyPathCommitSession(HRESULT hr, HRESULT hr_session, bool completed) noexcept {
  if (!KeyPathLogging() || secure_input_.load(std::memory_order_relaxed)) return;
  try {
    std::string_view mode = "request_failed";
    if (SUCCEEDED(hr)) {
      mode = hr_session == TF_S_ASYNC ? "queued"
             : FAILED(hr_session)     ? "refused"
             : completed              ? "ran"
                                      : "not_run";
    }
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_commit",
               {{"mode", SafeLogText(std::string(mode))},
                {"hr", static_cast<int64_t>(SUCCEEDED(hr) ? hr_session : hr)},
                {"completed", completed}});
  } catch (...) {
  }
}

void TextService::LogKeyPathTerminatedCommit(std::string_view action,
                                             std::string_view match) noexcept {
  if (!KeyPathLogging() || secure_input_.load(std::memory_order_relaxed)) return;
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_terminated_commit",
               {{"range_empty", true},
                {"action", SafeLogText(std::string(action))},
                {"match", SafeLogText(std::string(match))}});
  } catch (...) {
  }
}

void TextService::LogKeyPathCommitUndo(std::string_view action, std::string_view reason) noexcept {
  if (!KeyPathLogging() || secure_input_.load(std::memory_order_relaxed)) return;
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_commit_undo",
               {{"action", SafeLogText(std::string(action))},
                {"reason", SafeLogText(std::string(reason))}});
  } catch (...) {
  }
}

void TextService::DropCommitUndoTarget(std::string_view reason) noexcept {
  if (!commit_undo_target_) return;
  commit_undo_target_.reset();
  LogKeyPathCommitUndo("dropped", reason);
}

// DEV-1845: what the TIP did when the app edited the composition. Only fixed
// words: never a key, the text or the reading.
void TextService::LogKeyPathExternalEdit(std::string_view trigger, bool range_empty,
                                         std::string_view action) noexcept {
  if (!KeyPathLogging() || secure_input_.load(std::memory_order_relaxed)) return;
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_external_edit",
               {{"trigger", SafeLogText(std::string(trigger))},
                {"range_empty", range_empty},
                {"action", SafeLogText(std::string(action))}});
  } catch (...) {
  }
}

void TextService::LogInputGateOnChange(const azookey::tsf::InputGateDecision& gate,
                                       bool secure) noexcept {
  // Scope values are InputScope enum numbers and the classes are fixed words;
  // nothing here is field text. One record per change of field.
  try {
    if (!TipRuntimeLogger().enabled()) return;
    const auto focus = azookey::tsf::InputScopeClassName(gate.focus);
    const auto scope_class = azookey::tsf::InputScopeClassName(gate.scope.classification);
    const auto scope_status = azookey::tsf::InputScopeProbeStatusName(gate.scope.status);
    std::string signature;
    signature.append(gate.keyboard_disabled ? "1" : "0")
        .append("|")
        .append(focus)
        .append("|")
        .append(scope_status)
        .append("|")
        .append(gate.scope.scopes)
        .append("|")
        .append(gate.scope.value_result ? std::to_string(*gate.scope.value_result) : "")
        .append(secure ? "|1" : "|0");
    if (signature == input_gate_logged_signature_) return;
    input_gate_logged_signature_ = std::move(signature);
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "input_gate",
               {{"keyboard_disabled", gate.keyboard_disabled},
                {"focus", SafeLogText(std::string(focus))},
                {"scope_status", SafeLogText(std::string(scope_status))},
                {"scope_class", SafeLogText(std::string(scope_class))},
                {"scopes", SafeLogText(gate.scope.scopes)},
                // An empty key leaves the field out: GetValue was not called.
                {gate.scope.value_result ? "get_value_hr" : "",
                 static_cast<int64_t>(gate.scope.value_result.value_or(S_OK))},
                {"gate_secure", gate.secure},
                {"gate_ai_allowed", gate.ai_allowed},
                {"gate_learning_allowed", gate.learning_allowed},
                {"secure", secure}});
  } catch (...) {
  }
}

void TextService::LogKeyboardOpenState(std::string_view event, std::string_view source,
                                       bool open_before) const noexcept {
  try {
    if (!TipRuntimeLogger().enabled()) return;
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, event,
               {{"source", SafeLogText(std::string(source))},
                {"compartment", SafeLogText(DescribeKeyboardOpenValue(keyboard_open_compartment_))},
                {"open_before", open_before},
                {"open", keyboard_open_},
                {"alnum_mode", alnum_mode_},
                {"imm_open", SafeLogText(DescribeImmOpenStatus())},
                {"conversion_mode", ReadConversionModeForLog(thread_mgr_)},
                {"pending_initial_open", keyboard_open_pending_document_ != nullptr},
                {"thread_id", static_cast<uint64_t>(GetCurrentThreadId())}});
  } catch (...) {
  }
}

void TextService::RefreshKeyboardOpen(std::string_view source) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!keyboard_open_compartment_) return;
  VARIANT value;
  VariantInit(&value);
  const HRESULT hr = keyboard_open_compartment_->GetValue(&value);
  const bool valid = SUCCEEDED(hr) && value.vt == VT_I4;
  const bool open = valid && value.lVal != 0;
  VariantClear(&value);
  const bool open_before = keyboard_open_;
  if (valid && open != keyboard_open_) {
    keyboard_open_ = open;
    alnum_mode_ = false;
    character_form_cycle_state_.reset();
    recent_character_form_commit_.reset();
    // The same lifecycle commit path used for focus loss auto-commits text.
    // Preserve a denied composition so a later TSF edit session can retry.
    CleanupForLifecycleLoss(active_context_, /*release_active_context=*/false,
                            LifecycleCleanupFailurePolicy::PreserveComposition);
    // M67 (app-profile-spec §13.4): an On from outside the TIP, or the TIP's
    // own initial open, loses the alphanumeric mode an input scope field chose.
    if (open && !keyboard_open_by_user_) ApplyInputScopeFieldAfterAutoOpen();
  }
  LogKeyboardOpenState("keyboard_open_refresh", source, open_before);
  UpdateInputModeLangBar();
}

void TextService::UpdateInputModeLangBar() {
  input_mode_langbar_.Update(ResolveInputModeIndicator(keyboard_open_, alnum_mode_));
}

void TextService::OnInputModeLangBarClick(TfLBIClick click, POINT point, const RECT* area) {
  AZOOKEY_ASSERT_UI_THREAD();
  // A left click flips on/off like Hankaku/Zenkaku; a right click opens the menu.
  if (click == TF_LBI_CLK_RIGHT) {
    ShowInputModeLangBarMenu(point, area);
    return;
  }
  if (click != TF_LBI_CLK_LEFT) return;
  recent_character_form_commit_.reset();
  if (keyboard_open_)
    (void)CloseKeyboardCommittingShownText(nullptr, "langbar_click");
  else
    (void)SetKeyboardOpen(true, "langbar_click");
}

void TextService::ShowInputModeLangBarMenu(POINT point, const RECT* area) {
  AZOOKEY_ASSERT_UI_THREAD();
  InputModeMenuState state;
  state.indicator = ResolveInputModeIndicator(keyboard_open_, alnum_mode_);
  state.live_conversion = local_settings_.LiveConversionSnapshot();
  state.prediction = local_settings_.PredictionEnabledSnapshot();
  state.prediction_by_app_profile =
      local_settings_.PredictionSetByAppProfile(foreground_app_.Get(), WindowsAppNameEqual);
  state.settings_writable = !settings_path_.empty() && SettingsMenuWritable();
  const uint64_t epoch = activation_epoch_;
  const auto command = ShowInputModeMenu(BuildInputModeMenu(state), point, area);
  // The menu ran a modal loop; a deactivation meanwhile ends what it chose.
  if (command == InputModeMenuCommand::None || epoch != activation_epoch_) return;
  if ((command == InputModeMenuCommand::LiveConversion ||
       command == InputModeMenuCommand::Prediction) &&
      !state.settings_writable)
    return;
  RunInputModeMenuCommand(command, state);
}

void TextService::RunInputModeMenuCommand(InputModeMenuCommand command,
                                          const InputModeMenuState& shown) {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
  switch (command) {
    case InputModeMenuCommand::Hiragana:
      recent_character_form_commit_.reset();
      // Opens from off; from alphanumeric returns to hiragana.
      (void)SetKeyboardOpen(true, "langbar_menu");
      return;
    case InputModeMenuCommand::Alphanumeric:
      if (alnum_mode_ && keyboard_open_) return;
      if (!keyboard_open_) (void)SetKeyboardOpen(true, "langbar_menu");
      if (!keyboard_open_) return;
      // The same commit and guard as the ToggleAlnum key.
      CleanupForLifecycleLoss(active_context_, /*release_active_context=*/false,
                              LifecycleCleanupFailurePolicy::PreserveComposition);
      if (composition_ || committing_) return;
      NoteUserInputModeSwitch();
      alnum_mode_ = true;
      character_form_cycle_state_.reset();
      recent_character_form_commit_.reset();
      UpdateInputModeLangBar();
      return;
    case InputModeMenuCommand::Direct:
      recent_character_form_commit_.reset();
      if (keyboard_open_) (void)CloseKeyboardCommittingShownText(nullptr, "langbar_menu");
      return;
    // The opposite of the check the user saw, even if the file changed while
    // the menu was open.
    case InputModeMenuCommand::LiveConversion:
      ToggleSettingFromMenu("liveConversion", !shown.live_conversion);
      return;
    case InputModeMenuCommand::Prediction:
      ToggleSettingFromMenu("predictionEnabled", !shown.prediction);
      return;
    case InputModeMenuCommand::OpenSettings: {
      constexpr LANGID langid = 0x0411;  // The profile DllMain registers.
      const HRESULT hr =
          LaunchSettingsApplication(nullptr, langid, kTextServiceProfileGuid, L"input");
      RuntimeLog(FAILED(hr) ? azookey::logging::RuntimeLogLevel::Warn
                            : azookey::logging::RuntimeLogLevel::Info,
                 FAILED(hr) ? "settings_launch_failed" : "settings_launch",
                 {{"hr", static_cast<int64_t>(hr)}, {"langid", static_cast<uint64_t>(langid)}});
      return;
    }
    case InputModeMenuCommand::None:
      return;
  }
}

void TextService::ToggleSettingFromMenu(std::string_view key, bool value) {
  AZOOKEY_ASSERT_UI_THREAD();
  // On the UI thread, so a busy file gives up quickly; the settings app and
  // the Host hold the lock only for one read and replace.
  constexpr std::chrono::milliseconds kLockTimeout{500};
  const auto status = WriteTipBoolSetting(settings_path_, key, value, kLockTimeout);
  RuntimeLog(status == TipSettingWriteStatus::Written ? azookey::logging::RuntimeLogLevel::Info
                                                      : azookey::logging::RuntimeLogLevel::Warn,
             "langbar_menu_setting_write",
             {{"setting", SafeLogText(std::string(key))},
              {"result", SafeLogText(std::string(TipSettingWriteStatusName(status)))}});
  // Every TIP follows the file through its watch. Of the two switches the
  // Host reads only liveConversion (dynamic punctuation), and UpdateConfig
  // also reloads the model, so it is sent for that one alone.
  if (status != TipSettingWriteStatus::Written || key != "liveConversion") return;
#ifdef AZOOKEY_TSF_TESTING
  ++host_config_reloads_;
  // Never the real Host's pipe from a test.
  if (ipc_pipe_name_for_test_.empty()) return;
#endif
  // The UpdateConfig of a retry in flight may have read the file before this
  // write; one more goes once it ends (OnCandidatesReady).
  if (retry_in_flight_.load(std::memory_order_acquire)) {
    host_config_reload_pending_ = true;
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "langbar_menu_host_reload_deferred");
    return;
  }
  RetryModelFromUi();
}

STDMETHODIMP TextService::OnChange(REFGUID rguid) {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
  if (rguid != GUID_COMPARTMENT_KEYBOARD_OPENCLOSE) return S_OK;
  try {
    RefreshKeyboardOpen("compartment_change");
    ReopenIfInitialOpenWasUndone();
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::OnChange", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::OnChange", E_FAIL);
    return E_FAIL;
  }
}

HRESULT TextService::ToggleKeyboardOpen() { return SetKeyboardOpen(!keyboard_open_, "toggle_key"); }

HRESULT TextService::SetKeyboardOpen(bool open, std::string_view source) {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
  if (!keyboard_open_compartment_ || client_id_ == TF_CLIENTID_NULL) return E_UNEXPECTED;
  // M67 (app-profile-spec §13.4): the field keeps the user's choice.
  NoteUserInputModeSwitch();
  if (open == keyboard_open_) {
    // On and off keys do not toggle. On while alphanumeric returns to hiragana;
    // alphanumeric mode never holds a composition, so nothing is committed.
    if (open && alnum_mode_) {
      alnum_mode_ = false;
      character_form_cycle_state_.reset();
      recent_character_form_commit_.reset();
    }
    LogKeyboardOpenState("keyboard_open_refresh", source, keyboard_open_);
    UpdateInputModeLangBar();
    // No change of state: a restore that closes a new document right after
    // its first focus is still undone once (spec §4.1).
    return S_OK;
  }
  // The user chose the state; a pending initial open must not undo it.
  keyboard_open_pending_document_ = nullptr;
  VARIANT value;
  VariantInit(&value);
  value.vt = VT_I4;
  value.lVal = open ? 1 : 0;
  // The compartment notifies its sinks, this TIP's OnChange included, inside
  // SetValue; that notification is the user's change too.
  const bool by_user_before = std::exchange(keyboard_open_by_user_, true);
  HRESULT hr = E_FAIL;
  try {
    hr = keyboard_open_compartment_->SetValue(client_id_, &value);
    // Closing commits what is left through RefreshKeyboardOpen, the lifecycle
    // path that commits the shown text (spec §4.3).
    if (SUCCEEDED(hr)) RefreshKeyboardOpen(source);
  } catch (...) {
    keyboard_open_by_user_ = by_user_before;
    throw;
  }
  keyboard_open_by_user_ = by_user_before;
  return hr;
}

bool TextService::HasInputToCommitBeforeClose() const {
  return composition_ || !preedit_kana_.empty() || romaji_.HasPending() ||
         candidate_ui_.IsShowing() || !batch_raw_romaji_.empty() || !shown_batch_segments_.empty();
}

HRESULT TextService::CloseKeyboardCommittingShownText(ITfContext* context,
                                                      std::string_view source) {
  ITfContext* target = context ? context : active_context_;
  // Segment-editing-spec §4, §5.2: Enter would commit a resized first segment
  // alone. What it shows is committed instead: while its candidates are
  // awaited, the reading through the lifecycle path below, unobserved; once
  // they show, the candidate and the remaining reading as typing commits them.
  const bool can_close =
      keyboard_open_ && keyboard_open_compartment_ && client_id_ != TF_CLIENTID_NULL && target;
  const bool resizing = can_close && !committing_ && ResizingSegment();
  if (resizing && !input_state_.awaiting_segment_candidates()) {
    const HRESULT hr = ApplyInputStateResult(target, CommitShownSegmentResult());
    if (FAILED(hr)) return hr;
    // A refused commit waits for its retry, still on (spec §4.2).
    if (committing_) return S_OK;
  } else if (!resizing && can_close && HasInputToCommitBeforeClose()) {
    // Spec §4.2: an off key commits what is shown (the live conversion, the
    // selected candidate) the way Enter does, without waiting for a final
    // punctuation request, before closing.
    commit_before_close_ = true;
    BOOL committed = FALSE;
    HRESULT hr = S_OK;
    try {
      replaying_key_ = true;
      hr = OnKeyDown(target, VK_RETURN, 0, &committed);
    } catch (...) {
      commit_before_close_ = false;
      throw;
    }
    commit_before_close_ = false;
    if (FAILED(hr)) return hr;
    // A refused edit session keeps the text (or a commit queued for retry),
    // and so does an Enter that waits, such as for a batch conversion: stay on
    // so the text is neither lost nor committed as its reading. The key is consumed.
    // An Enter that the state does not take closes as an off from outside the
    // TIP does, through the lifecycle path.
    if (committing_ || (committed && HasInputToCommitBeforeClose())) return S_OK;
  }
  return SetKeyboardOpen(false, source);
}

namespace {
// Spec §3.7: U+3000 at the selection, with no composition and nothing to learn.
class FullWidthSpaceEditSession final : public ITfEditSession {
 public:
  explicit FullWidthSpaceEditSession(ITfContext* context) : context_(context) {}

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfEditSession) return E_NOINTERFACE;
    *out = static_cast<ITfEditSession*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = static_cast<ULONG>(InterlockedDecrement(&refs_));
    if (!refs) delete this;
    return refs;
  }
  STDMETHODIMP DoEditSession(TfEditCookie cookie) override {
    ran_ = true;
    TF_SELECTION selection{};
    ULONG fetched = 0;
    HRESULT hr = context_->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &fetched);
    if (FAILED(hr)) return hr;
    if (!fetched || !selection.range) return E_FAIL;
    Microsoft::WRL::ComPtr<ITfRange> range;
    range.Attach(selection.range);
    constexpr wchar_t kSpace[] = L"\x3000";
    hr = range->SetText(cookie, 0, kSpace, 1);
    if (FAILED(hr)) return hr;
    if (SUCCEEDED(range->Collapse(cookie, TF_ANCHOR_END)))
      context_->SetSelection(cookie, 1, &selection);
    inserted_ = true;
    return S_OK;
  }

  // A session that ran and could not write (no selection, a refused SetText)
  // differs from one TSF never ran because the lock was not granted.
  bool ran() const { return ran_; }
  bool inserted() const { return inserted_; }

 private:
  ~FullWidthSpaceEditSession() = default;

  LONG refs_{1};
  ITfContext* context_;
  bool ran_{false};
  bool inserted_{false};
};
}  // namespace

bool TextService::InsertsFullWidthSpace(ITfContext* context, WPARAM key, uint32_t modifiers) const {
  if (!context || key != VK_SPACE || (modifiers & ~core::kModifierShift) != 0) return false;
  if (!keyboard_open_ || alnum_mode_ || committing_ || bracket_composition_ || reconversion_list_ ||
      UnicodeInputActive() || HasInputToCommitBeforeClose())
    return false;
  const bool shift = (modifiers & core::kModifierShift) != 0;
  if (local_settings_.FullWidthSpaceSnapshot() == shift) return false;
  // A read-only document keeps the app's own Space (spec §3.7).
  TF_STATUS status{};
  return !(SUCCEEDED(context->GetStatus(&status)) && (status.dwDynamicFlags & TF_SD_READONLY));
}

HRESULT TextService::InsertFullWidthSpace(ITfContext* context, bool retry) {
  full_width_space_context_.Reset();
  if (!context) return E_INVALIDARG;
  recent_character_form_commit_.reset();
  auto* session = new (std::nothrow) FullWidthSpaceEditSession(context);
  if (!session) return E_OUTOFMEMORY;
  HRESULT hr_session = E_FAIL;
  const HRESULT hr =
      context->RequestEditSession(client_id_, session, TF_ES_SYNC | TF_ES_READWRITE, &hr_session);
  // RequestEditSession can report S_OK for a sync session that did not run.
  const bool inserted = SUCCEEDED(hr) && SUCCEEDED(hr_session) && session->inserted();
  const bool ran = session->ran();
  session->Release();
  if (inserted) return S_OK;
  // Spec §3.7: only a lock not granted (TF_E_SYNCHRONOUS, or S_OK from a
  // session that never ran) waits, and only for one retry. Anything else
  // drops the space: a context that cannot write it (read-only, no selection,
  // a refused SetText), and a session that may still run later
  // (TF_S_ASYNC), which a retry would insert twice.
  const bool read_only = hr == TS_E_READONLY || hr_session == TS_E_READONLY;
  const bool lock_refused =
      SUCCEEDED(hr) && !ran && (hr_session == TF_E_SYNCHRONOUS || hr_session == S_OK);
  const bool waits = !retry && lock_refused;
  if (waits) full_width_space_context_ = context;
  // The reason only: never the key, the text or the timing.
  const char* reason = waits       ? "lock"
                       : retry     ? "retry_failed"
                       : read_only ? "read_only"
                                   : "write_failed";
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
               waits ? "full_width_space_waits_for_lock" : "full_width_space_dropped",
               {{"reason", SafeLogText(reason)}});
  } catch (...) {
  }
  return E_FAIL;
}

HRESULT TextService::ResolvePendingFullWidthSpace(ITfContext* context) {
  if (!full_width_space_context_) return S_OK;
  Microsoft::WRL::ComPtr<ITfContext> pending = std::move(full_width_space_context_);
  full_width_space_context_.Reset();
  // A key from another context is not where the space was typed, and a
  // context that disabled the keyboard takes no input: drop it.
  const bool same_context = SameComIdentity(context, pending.Get());
  if (!same_context || azookey::tsf::IsContextKeyboardDisabled(context)) {
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "full_width_space_dropped",
                 {{"reason", SafeLogText(same_context ? "keyboard_disabled" : "context_changed")}});
    } catch (...) {
    }
    return S_OK;
  }
  const HRESULT hr = InsertFullWidthSpace(pending.Get(), /*retry=*/true);
  return hr == E_OUTOFMEMORY ? hr : S_OK;
}

HRESULT TextService::HandleOpenCloseKey(OpenCloseKeyAction action, WPARAM key,
                                        ITfContext* context) {
  recent_character_form_commit_.reset();
  // The source names the key family for keyboard_open_refresh, never the code.
  switch (action) {
    case OpenCloseKeyAction::Open:
      return SetKeyboardOpen(true, key == VK_CONVERT ? "convert_key" : "ime_on_key");
    case OpenCloseKeyAction::Close:
      return CloseKeyboardCommittingShownText(
          context, key == VK_NONCONVERT ? "nonconvert_key" : "ime_off_key");
    case OpenCloseKeyAction::Toggle:
      // Hankaku/Zenkaku closes as VK_IME_OFF does (DEV-1743).
      return keyboard_open_ ? CloseKeyboardCommittingShownText(context, "toggle_key")
                            : ToggleKeyboardOpen();
    case OpenCloseKeyAction::None:
      break;
  }
  return S_FALSE;
}

STDMETHODIMP TextService::OnSetFocus(BOOL foreground) try {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
  EndProofreadPress();
  NoteDoubleTapKeysUnseen();
  if (!foreground) {
    ReleaseProofreadRange();
    ResetTypoTracking();
    if (HoldsShownFirstKey())
      CommitHeldFirstKey();  // DEV-2733: as in OnKillThreadFocus.
    else
      CleanupForLifecycleLoss(active_context_, /*release_active_context=*/true,
                              LifecycleCleanupFailurePolicy::PreserveComposition);
  }
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnSetFocus", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnSetFocus", E_FAIL);
  return E_FAIL;
}

// tsf-deep-integration-spec section 4.5 (DEV-2094): an app may keep its
// composition when the focus moves to another process, and no other sink tells
// the TIP. The prediction window goes, a result on its way is dropped with the
// generation, and nothing asks again until the thread has the focus back; the
// next key there asks. The candidate window and the composition stay.
STDMETHODIMP TextService::OnKillThreadFocus() try {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
  EndProofreadPress();
  InvalidateCandidateExposure();
  if (!std::exchange(thread_focus_lost_, true))
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "thread_focus_changed",
               {{"focus", SafeLogText("lost")}});
  ClearPrediction();
  // DEV-2733: no document of this app comes next, so the held key commits now.
  if (HoldsShownFirstKey()) CommitHeldFirstKey();
  ReleaseProofreadRange();
  return S_OK;
} catch (...) {
  LogComBoundaryException("TextService::OnKillThreadFocus", E_FAIL);
  return E_FAIL;
}

STDMETHODIMP TextService::OnSetThreadFocus() try {
  AZOOKEY_ASSERT_UI_THREAD();
  NoteDoubleTapKeysUnseen();
  if (std::exchange(thread_focus_lost_, false))
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "thread_focus_changed",
               {{"focus", SafeLogText("regained")}});
  return S_OK;
} catch (...) {
  LogComBoundaryException("TextService::OnSetThreadFocus", E_FAIL);
  return E_FAIL;
}

bool TextService::PairsBracketsHere(const core::BracketSettings& settings) {
  // M67 (app-profile-spec §13.5): the field outranks a profile's "on".
  return settings.pairing.enabled && !InputScopeSuppressesBrackets() &&
         core::BracketPairingEnabledForApp(settings, foreground_app_.Get(), WindowsAppNameEqual);
}

HRESULT TextService::HandleBracketKey(ITfContext* context, WPARAM key, LPARAM key_data, BOOL* eaten,
                                      bool test_only, bool& handled,
                                      std::optional<std::string_view> kana) {
  handled = false;
  if (bracket_composition_) {
    if (test_only && (key == VK_ESCAPE || key == VK_RETURN)) {
      *eaten = TRUE;
      handled = true;
      return S_OK;
    }
    if (!test_only) {
      const HRESULT finish =
          BracketEditSession::Finish(*this, context, client_id_, key == VK_ESCAPE);
      if (FAILED(finish) && bracket_composition_) {
        *eaten = TRUE;
        handled = true;
        return S_OK;
      }
      if (key == VK_ESCAPE || key == VK_RETURN) {
        *eaten = TRUE;
        handled = true;
        return S_OK;
      }
    }
  }
  const auto settings = local_settings_.Snapshot();
  const bool alnum = settings.input_mode != core::BracketInputMode::Hiragana;
  if (!PairsBracketsHere(settings)) return S_OK;
  const bool enabled = !alnum || settings.pairing.enabled_in_alnum_mode;
  const auto raw = BracketCharacter(key, key_data, kana);
  // DEV-1748: after a pending n the ' separates ん before it can open a quote pair.
  if (raw == L'\'' && !candidate_ui_.IsShowing() &&
      PendingNTakesApostrophe(romaji_, batch_raw_romaji_, batch_romaji_table_))
    return S_OK;
  const char32_t codepoint = raw ? BracketCodepoint(*raw, settings.input_mode) : 0;
  const bool bracket =
      enabled &&
      core::EvaluateBracketInput(codepoint, alnum, {}, settings.pairing, settings.Table()).type !=
          core::BracketPairingActionType::kPassThrough;
  const bool has_preedit = !preedit_kana_.empty() || romaji_.HasPending();
  const bool candidates_visible = candidate_ui_.IsShowing();
  // Batch accumulation owns raw romaji, including the raw bracket spelling. A selection
  // whose window has closed is committed below instead.
  if (enabled && raw && BatchRomajiEnabled() && has_preedit && !ShowsClosedSelection() &&
      core::EvaluateBracketInput(*raw, false, {}, settings.pairing, settings.Table()).type !=
          core::BracketPairingActionType::kPassThrough) {
    handled = true;
    *eaten = TRUE;
    if (test_only) {
      *eaten = TRUE;
      return S_OK;
    }
    const auto saved_raw = batch_raw_romaji_;
    const auto saved_preedit = preedit_kana_;
    core::AppendUtf8(batch_raw_romaji_, *raw);
    RefreshBatchPreeditSurface();
    const HRESULT update = RequestPreeditUpdate(context);
    if (FAILED(update)) {
      batch_raw_romaji_ = saved_raw;
      preedit_kana_ = saved_preedit;
      return update;
    }
    batch_query_in_progress_ = false;
    ClearCandidateStateForLifecycle();
    CancelPendingQueriesForLifecycle();
    *eaten = TRUE;
    return S_OK;
  }
  if (bracket) {
    handled = true;
    *eaten = TRUE;
    if (test_only) {
      *eaten = TRUE;
      return S_OK;
    }
    if (has_preedit || candidates_visible) {
      // DEV-2981: a selection whose window has closed is committed like a shown one.
      const bool core_selecting = !candidates_visible && ShowsSelectedCoreCandidate() &&
                                  !input_state_.awaiting_segment_candidates();
      const HRESULT commit =
          core_selecting ? ApplyInputStateResult(context, CommitShownSegmentResult())
          : candidates_visible || ShowsClosedSelection() ? CommitSelected(context)
                                                         : CommitPreeditAsIs(context);
      // Match the existing pending-commit path: consume this key, preserve the
      // commit, and let the next key retry without mixing in another edit.
      if (FAILED(commit) || committing_) return commit == E_OUTOFMEMORY ? commit : S_OK;
    }
    // A mark that ends here leaves a caret, which the hint must see.
    (void)AwaitsProofreadMarkEnd(context);
    const auto hint = BracketEditSession::ReadHint(context, client_id_);
    const auto action =
        core::EvaluateBracketInput(codepoint, alnum, hint, settings.pairing, settings.Table());
    bool applied = false;
    const HRESULT result =
        BracketEditSession::Apply(*this, context, client_id_, action, settings, applied);
    if (applied) {
      // Inserted bracket text is an unobserved commit (legacy-parity-spec §7.2).
      // A Backspace now erases the bracket, not the word committed before it.
      last_learned_commit_pairs_.clear();
      undo_target_.reset();
      DropCommitUndoTarget("bracket");  // commit-undo-spec §4.1.
      if (active_context_ != context) {
        if (active_context_) active_context_->Release();
        active_context_ = context;
        active_context_->AddRef();
      }
      *eaten = TRUE;
      if (FAILED(result))
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "bracket_caret_failed");
      return S_OK;
    }
    if (FAILED(result)) RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "bracket_edit_failed");
    return result == E_OUTOFMEMORY ? result : S_OK;
  }
  if (enabled && key == VK_BACK && !has_preedit && !candidates_visible) {
    const auto hint = BracketEditSession::ReadHint(context, client_id_);
    const auto action =
        core::EvaluateBracketBackspace(alnum, hint, settings.pairing, settings.Table());
    if (action.type == core::BracketPairingActionType::kDeletePair) {
      handled = true;
      if (test_only) {
        *eaten = TRUE;
        return S_OK;
      }
      bool applied = false;
      const HRESULT result =
          BracketEditSession::Apply(*this, context, client_id_, action, settings, applied);
      // A failed revalidation must not delete newly changed text, or retract
      // the key claim already made by OnTestKeyDown.
      *eaten = TRUE;
      return result == E_OUTOFMEMORY ? result : S_OK;
    }
  }
  return S_OK;
}

HRESULT TextService::HandleEmojiKey(ITfContext* context, WPARAM key, LPARAM key_data, BOOL* eaten,
                                    bool test_only, bool& handled,
                                    std::optional<std::string_view> kana) {
  handled = false;
  // The existing directory watcher publishes settings without I/O on the key thread.
  if (const auto options = local_settings_.RewriterSnapshot()) {
    symbol_rewriter_.store(options->symbol, std::memory_order_relaxed);
    emoji_rewriter_.store(options->emoji, std::memory_order_relaxed);
    emoji_trigger_search_.store(options->trigger, std::memory_order_relaxed);
    emoji_max_candidates_.store(options->maximum, std::memory_order_relaxed);
    emoji_trigger_min_query_length_.store(options->minimum, std::memory_order_relaxed);
  }
  const bool enabled = emoji_rewriter_.load(std::memory_order_relaxed) &&
                       emoji_trigger_search_.load(std::memory_order_relaxed) &&
                       local_settings_.Snapshot().input_mode == core::BracketInputMode::Hiragana;
  if (!enabled && emoji_mode_ == EmojiMode::Inactive) return S_OK;
  const auto character = kana ? std::nullopt : CurrentBracketCharacter(key, key_data);
  const bool colon = character && *character == L':';
  const bool entering = emoji_mode_ == EmojiMode::Inactive && enabled && colon &&
                        CurrentPreeditSurface().empty() && !composition_ && !bracket_composition_;
  if (!entering && emoji_mode_ == EmojiMode::Inactive) return S_OK;
  if (!enabled && !test_only) {
    emoji_mode_ = EmojiMode::Inactive;
    CancelPendingQueriesForLifecycle();
    ClearCandidateStateForLifecycle();
    return S_OK;
  }
  const bool query_character =
      character &&
      ((*character >= L'A' && *character <= L'Z') || (*character >= L'a' && *character <= L'z') ||
       (*character >= L'0' && *character <= L'9') || *character == L'_' || *character == L'+' ||
       *character == L'-');
  const bool listing = emoji_mode_ == EmojiMode::Listing && candidate_ui_.IsShowing();
  // The list turns pages like every candidate list; digits still extend the
  // query (legacy-parity-spec §1.4「候補のページ」, candidate-rewriter-spec §11).
  // Unmodified only, as while Selecting (spec §1.4).
  const bool page_key = (key == VK_PRIOR || key == VK_NEXT) &&
                        (CurrentKeyModifiers() & azookey::core::kModifierShift) == 0;
  if (entering || query_character || colon || key == VK_BACK || key == VK_ESCAPE ||
      key == VK_RETURN ||
      (listing && (key == VK_UP || key == VK_DOWN || key == VK_SPACE || page_key))) {
    handled = true;
    *eaten = TRUE;
  }
  if (test_only) return S_OK;
  if (listing && (key == VK_RETURN || colon)) return CommitSelected(context);
  if (listing && page_key) {
    const auto hr = candidate_ui_.MovePage(key == VK_NEXT);
    if (SUCCEEDED(hr)) selected_candidate_idx_ = candidate_ui_.GetSelected();
    return FAILED(hr) ? hr : S_OK;
  }
  if (listing && (key == VK_UP || key == VK_DOWN || key == VK_SPACE)) {
    const auto hr = candidate_ui_.MoveSelection(key == VK_UP ? -1 : 1);
    if (SUCCEEDED(hr)) selected_candidate_idx_ = candidate_ui_.GetSelected();
    return hr;
  }
  if (key == VK_ESCAPE) {
    CancelPendingQueriesForLifecycle();
    ClearCandidateStateForLifecycle();
    emoji_mode_ = listing ? EmojiMode::Collecting : EmojiMode::Inactive;
    return S_OK;
  }
  if (key == VK_RETURN) return CommitPreeditAsIs(context);
  if (!entering && !query_character && key != VK_BACK && !colon) {
    // Leave the literal query in composition and process this key normally.
    emoji_mode_ = EmojiMode::Inactive;
    CancelPendingQueriesForLifecycle();
    ClearCandidateStateForLifecycle();
    return S_OK;
  }
  const auto previous = preedit_kana_;
  const auto previous_mode = emoji_mode_;
  if (entering)
    preedit_kana_ = ":";
  else if (key == VK_BACK) {
    if (!preedit_kana_.empty()) preedit_kana_.pop_back();  // query is ASCII only
  } else
    preedit_kana_.push_back(static_cast<char>(*character));
  emoji_mode_ =
      preedit_kana_.empty() || (!entering && colon) ? EmojiMode::Inactive : EmojiMode::Collecting;
  const auto hr = RequestPreeditUpdate(context);
  if (FAILED(hr)) {
    preedit_kana_ = previous;
    emoji_mode_ = previous_mode;
    return hr;
  }
  CancelPendingQueriesForLifecycle();
  ClearCandidateStateForLifecycle();
  if (emoji_mode_ != EmojiMode::Inactive && preedit_kana_.size() > 1 &&
      preedit_kana_.size() - 1 >= emoji_trigger_min_query_length_.load(std::memory_order_relaxed)) {
    PostQueryCandidates(context, {}, false, preedit_kana_.substr(1));
  }
  return S_OK;
}

STDMETHODIMP TextService::OnTestKeyDown(ITfContext* context, WPARAM wParam, LPARAM lParam,
                                        BOOL* eaten) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!eaten) return E_INVALIDARG;
  *eaten = FALSE;
  // A key between the two presses of a double tap breaks it, even one a host
  // never delivers to OnKeyDown because the probe left it to the app.
  ForgetDoubleTapUnless(wParam);
  const uint32_t message_time = KeyMessageTime();
  const ProofreadPressKey proofread_key =
      BeginProofreadPressKey(wParam, /*probe=*/true, /*replayed=*/false);
  // DEV-1637: the answer this key leaves with, on every return path.
  struct KeyPathRecord {
    TextService& service;
    ITfContext* context;
    WPARAM key;
    LPARAM key_data;
    const BOOL* eaten;
    uint32_t message_time;
    ProofreadPressKey proofread_key;
    ~KeyPathRecord() {
      // The application acts on this key, so no mark may stand over its text.
      if (!*eaten && service.proofread_mark_ && !IsModifierOnlyKey(key)) {
        try {
          service.ClearReconversionState();
        } catch (...) {
          LogComBoundaryException("TextService::OnTestKeyDown", E_FAIL);
        }
      }
      service.NoteKeyLeftToApp(context, key, *eaten);
      // As in OnKeyDown, a press that ended while the probe ran stays ended. The
      // key itself is still to come and keeps the answer.
      if (service.proofread_press_ends_ != proofread_key.ends) {
        if (!*eaten) proofread_key.answer = ProofreadPress::Left;
        if (IsProofreadKey(key, CurrentKeyModifiers()))
          service.ended_proofread_probe_ =
              EndedProofreadProbe{proofread_key.answer,
                                  service.proofread_press_releases_ != proofread_key.releases,
                                  {message_time, service.KeyMessageTime()}};
      } else if (!*eaten) {
        service.NoteProofreadPress(key, ProofreadPress::Left);
      }
      if (!*eaten) service.NoteDoubleTapKeySeen(key, key_data);
      service.LogKeyPath("test", context, key, *eaten);
    }
  } key_path_record{*this, context, wParam, lParam, eaten, message_time, proofread_key};
  // DEV-1845: an edit key left to the app marks only the termination before
  // the next key. A session that ran without an OnEndEdit is forgotten too.
  app_edit_key_passed_ = false;
  tip_edit_session_ran_ = false;
  bracket_test_context_ = nullptr;
  // Read before this key ends any input below; the held Enter is already pressed.
  const bool input_at_press = !final_punctuation_hold_ && ShowsInputOrCandidates();
  try {
    // DEV-2733: a key without a document switch ends the hold; it starts anew.
    if (HoldsShownFirstKey()) CommitHeldFirstKey();
    EndAwaitedProofreadMarkBeforeKey(context, wParam, lParam);
    // TSF probes every key before OnKeyDown, and the probe tracks the key for
    // typo and undo learning. A held Enter commits first so that tracking, and
    // the eaten answer below, see the state after the commit (section 7.3).
    // A character key waits with the held Enter instead (DEV-1794).
    if (HoldsKeyForFinalPunctuation(context, wParam, lParam)) {
      *eaten = TRUE;
      return S_OK;
    }
    // DEV-1927: Shift and the other modifiers alone leave the wait running, so
    // no commit is asked for inside this probe, where an app may refuse or
    // queue the lock; the answer or the timer commits with the punctuation.
    if (LeavesFinalPunctuationHold(context, wParam)) {
      LogKeyPathHold("kept", "test_key");
      return S_OK;
    }
    if (final_punctuation_hold_) ResolveFinalPunctuationHold("test_key");
    TrackTypoKey(context, wParam);
    TrackUndoKey(context, wParam);
    TrackCommitUndoKey(wParam, lParam);
    typo_test_key_context_ = context;
    typo_test_key_ = wParam;
#ifdef AZOOKEY_TSF_TESTING
    if (testing::ConsumeComBoundaryAllocationFailureForTest()) {
      throw std::bad_alloc();
    }
#endif

    if (!terminated_composition_surface_.empty() && !committing_) {
      if (wParam == VK_ESCAPE && SameComIdentity(context, active_context_)) {
        *eaten = TRUE;
        return S_OK;
      }
      const bool same_context = SameComIdentity(context, active_context_);
      CleanupForLifecycleLoss(active_context_, /*release_active_context=*/!same_context,
                              LifecycleCleanupFailurePolicy::PreserveComposition);
      if (!terminated_composition_surface_.empty()) {
        *eaten = TRUE;
        return S_OK;
      }
    }
    ResolveCarriedInput(context);
    ReprobeInputScopeFieldBeforeKey(context, wParam);

    // An app-disabled context (Chromium's password field) is not ours to
    // convert: TSF still calls the key sinks, so leave every key to the app.
    // Spec §3.7: a space whose lock was not granted is inserted again once,
    // before this key, which is then handled as usual. The probe does it, as
    // it finishes Unicode input, so a key the app takes lands after the space.
    // A disabled context drops it, so it never lands after a later key.
    if (const HRESULT space_hr = ResolvePendingFullWidthSpace(context); FAILED(space_hr))
      return space_hr;
    if (azookey::tsf::IsContextKeyboardDisabled(context)) {
      LogKeyPassthroughOnce(/*keyboard_disabled=*/true);
      return S_OK;
    }
    const uint32_t modifiers = CurrentKeyModifiers();
    const OpenCloseKeyAction open_close = ClassifyOpenCloseKey(
        static_cast<uint32_t>(wParam), modifiers, local_settings_.ConvertKeysActionSnapshot());
    const bool toggle_open = open_close != OpenCloseKeyAction::None;
    const bool takes_proofread_key =
        IsProofreadKey(wParam, modifiers) &&
        TakesProofreadKey(context, input_at_press, key_path_record.proofread_key);
    if ((!keyboard_open_ && !toggle_open) ||
        (alnum_mode_ && !toggle_open && wParam != VK_OEM_ATTN)) {
      LogKeyPassthroughOnce();
      return S_OK;
    }
    if (takes_proofread_key) {
      *eaten = TRUE;
      return S_OK;
    }
    if (candidate_ui_.IsShowingPredictions() && SameComIdentity(context, active_context_) &&
        (modifiers & (core::kModifierCtrl | core::kModifierAlt | core::kModifierWin)) == 0 &&
        (wParam == VK_ESCAPE || (wParam == VK_TAB && ((modifiers & core::kModifierShift) == 0 ||
                                                      shown_predictions_.size() > 1)))) {
      *eaten = TRUE;
      return S_OK;
    }
    if (EatsTabWhileAwaitingCandidateWindow(context, wParam, modifiers)) {
      *eaten = TRUE;
      return S_OK;
    }
    // TSF delivers OnKeyDown only for keys claimed here, so a key that ends
    // Unicode input must end it in this probe, before it is classified. This
    // commits from a test probe; hosts differ in whether they probe at all,
    // which the OnKeyDown call below covers.
    if (const HRESULT finish_hr = FinishUnicodeInputBeforeKey(context, wParam, modifiers);
        FAILED(finish_hr))
      return finish_hr;
    // DEV-1813: OnKeyDown holds this key for the candidate window.
    if (AwaitingCandidateWindow() && SameComIdentity(context, active_context_) &&
        ClassifyWindowWaitKey(wParam, lParam, modifiers, open_close) == WindowWaitKey::Hold) {
      *eaten = TRUE;
      return S_OK;
    }
    if (ConsumesCompositionEditChord(context, wParam, modifiers) ||
        ConsumesUndoKeyRepeat(context, wParam, lParam)) {
      *eaten = TRUE;
      return S_OK;
    }
    // Ctrl chords reach the IME only when they map to an implemented action.
    // Ctrl+Backspace while a commit waits for its retry stays the app's, as
    // before M69 (commit-undo-spec §3, §4.2 item 4).
    if (const auto chord =
            MapTipKey(wParam, modifiers, !preedit_kana_.empty() || romaji_.HasPending(),
                      candidate_ui_.IsShowing(), UnicodeInputActive());
        HasSystemModifier(modifiers) &&
        (!chord || (committing_ && IsActionKey(chord, core::UserAction::UndoCommit))) &&
        !(committing_ && !terminated_composition_surface_.empty()))
      return S_OK;
    if (committing_) {
      *eaten = TRUE;
      return S_OK;
    }
    // On, off and Hankaku/Zenkaku keys are the TIP's in every open state.
    if (open_close != OpenCloseKeyAction::None) {
      *eaten = TRUE;
      return S_OK;
    }

    if (reconversion_list_) {
      if (wParam == VK_ESCAPE || wParam == VK_RETURN || wParam == VK_UP || wParam == VK_DOWN ||
          ReconversionListPageOrDigit(wParam, modifiers)) {
        *eaten = TRUE;
        return S_OK;
      }
      ClearReconversionBeforeKey(context, wParam, lParam);
    }
    // Spec §3.7: decided before the map, where Idle's Space is a pass-through.
    if (InsertsFullWidthSpace(context, wParam, modifiers)) {
      *eaten = TRUE;
      return S_OK;
    }
    if (wParam == VK_CONVERT && modifiers == 0 && !composition_ && preedit_kana_.empty() &&
        context && !ResolvePrivacy(context, false).secure) {
      auto* function = new (std::nothrow) ReconversionFunction(client_id_, {});
      if (!function) return E_OUTOFMEMORY;
      ITfRange* selected = nullptr;
      std::wstring surface;
      const HRESULT hr = function->CaptureSelection(context, &selected, surface, nullptr,
                                                    proofread_left_range_.Get());
      function->Release();
      if (selected) selected->Release();
      if (hr == S_OK && !surface.empty()) *eaten = TRUE;
      if (hr == E_OUTOFMEMORY) return hr;
      if (*eaten) return S_OK;
    }

    // M18 actions are decided before the emoji and bracket handlers, matching
    // OnKeyDown's mode-key block.
    const auto m18_key =
        MapTipKey(wParam, modifiers, !preedit_kana_.empty() || romaji_.HasPending(),
                  candidate_ui_.IsShowing(), UnicodeInputActive());
    if (IsActionKey(m18_key, core::UserAction::ToggleDebugWindow)) {
      *eaten = ClaimsDebugWindowKey(context) ? TRUE : FALSE;
      return S_OK;
    }
    if (IsActionKey(m18_key, core::UserAction::Forget)) {
      *eaten = ClaimsForgetKey(context) ? TRUE : FALSE;
      return S_OK;
    }
    // commit-undo-spec §4.2: claimed on the record alone; OnKeyDown reads the
    // document and leaves the key to the app when the commit is not there.
    if (IsActionKey(m18_key, core::UserAction::UndoCommit)) {
      *eaten = ClaimsCommitUndoKey(context) ? TRUE : FALSE;
      return S_OK;
    }
    // F6-F10 with a reading, the Unicode buffer or the emoji query (spec §3.6).
    if (CommitFormFor(m18_key)) {
      *eaten = TRUE;
      return S_OK;
    }

    // Input-style-spec §4.1: a key of the kana table is decided here, ahead of
    // the key map, the emoji entry, bracket pairing and the symbol table. Over
    // the candidate window the key starts the next input (spec §2).
    const auto kana_key =
        LookupKanaKey(wParam, lParam, modifiers,
                      KanaInputStyleForKey(candidate_ui_.IsShowing() || ShowsClosedSelection()));
    const auto kana = kana_key ? std::optional(kana_key->kana) : std::nullopt;
    if (!HasSystemModifier(modifiers) && !UnicodeInputActive()) {
      bool emoji_handled = false;
      const HRESULT emoji_hr =
          HandleEmojiKey(context, wParam, lParam, eaten, true, emoji_handled, kana);
      if (FAILED(emoji_hr) || emoji_handled) return emoji_hr;
      bool bracket_handled = false;
      const HRESULT bracket_hr =
          HandleBracketKey(context, wParam, lParam, eaten, true, bracket_handled, kana);
      if (FAILED(bracket_hr) || bracket_handled) {
        if (*eaten) {
          bracket_test_context_ = context;
          bracket_test_key_ = wParam;
        }
        return bracket_hr;
      }
    }

    const bool has_preedit = !preedit_kana_.empty() || romaji_.HasPending();
    const bool cand_visible = candidate_ui_.IsShowing();
    const bool unicode_active = UnicodeInputActive();
    auto key_event = kana_key ? std::optional(KanaKeyEvent(*kana_key, modifiers, cand_visible))
                              : MapTipKey(wParam, modifiers, has_preedit, cand_visible,
                                          unicode_active, ResizesSegments());
    const auto composition_symbol =
        kana_key ? KanaPunctuationSymbol(kana_key->kana)
                 : TypedCompositionSymbol(wParam, lParam, BatchRomajiTakesSymbol());
    const auto decimal_digit =
        kana_key ? std::nullopt : TypedDecimalDigit(wParam, lParam, modifiers);
    core::RomajiKanaConverter input_romaji = romaji_;
    if (!has_preedit && batch_raw_romaji_.empty()) {
      input_romaji = {};
      input_romaji.SetCustomTable(local_settings_.RomajiSnapshot());
    }
    std::optional<char> custom_input;
    if (!kana_key && !unicode_active && !HasSystemModifier(modifiers) &&
        (!key_event || key_event->action == core::UserAction::Input)) {
      if (composition_symbol && input_romaji.CanContinueCustomWith(composition_symbol->raw))
        custom_input = composition_symbol->raw;
      else
        custom_input = CurrentCustomRomajiCharacter(wParam, lParam, input_romaji);
      if (!custom_input)
        custom_input = CurrentNSeparatorCharacter(wParam, lParam, input_romaji, batch_raw_romaji_,
                                                  batch_romaji_table_);
    }
    if (custom_input && !key_event)
      key_event = core::UserActionEvent{core::UserAction::Input, 0, modifiers, 0};

    using core::UserAction;
    if (IsActionKey(key_event, UserAction::StartUnicodeInput)) {
      *eaten = UnicodeInputRouted(key_event, has_preedit, cand_visible) ? TRUE : FALSE;
    } else if (unicode_active && (IsActionKey(key_event, UserAction::Input) ||
                                  IsActionKey(key_event, UserAction::Backspace))) {
      // The hex buffer owns digits and Backspace, which the empty preedit_kana_
      // would otherwise leave to the app.
      *eaten = TRUE;
    } else if (IsActionKey(key_event, UserAction::SelectByDigit)) {
      *eaten = TRUE;
    } else if (IsActionKey(key_event, UserAction::ToggleHiraKata)) {
      const bool can_cycle = CharacterFormEditSession::CanCycleSelection(
          context, client_id_, character_form_cycle_state_);
      *eaten = can_cycle || recent_character_form_commit_.has_value() ? TRUE : FALSE;
    } else if (decimal_digit && !custom_input && !BatchRomajiEnabled() &&
               number_rewriter_.load(std::memory_order_relaxed)) {
      *eaten = TRUE;
    } else if (!key_event) {
      // Not consumed in this state.
    } else if (key_event->action == UserAction::Input) {
      // The map decides the states a digit or symbol key is typed in (numpad
      // keys only with a reading); the layout's character decides whether the
      // reading takes it (spec section 3.5). A kana key always types its kana.
      if (kana_key || custom_input || (wParam >= 'A' && wParam <= 'Z') || composition_symbol ||
          decimal_digit)
        *eaten = TRUE;
    } else if (key_event->action == UserAction::Backspace) {
      *eaten = has_preedit ? TRUE : FALSE;
    } else if (key_event->action == UserAction::Forward ||
               key_event->action == UserAction::Backward) {
      // Segment-editing-spec §4: a resized first segment takes → / Ctrl+F (a
      // partial commit) and ← / Ctrl+B (nothing); the whole reading leaves them.
      *eaten = !shown_batch_segments_.empty() || ResizingSegment() ? TRUE : FALSE;
    } else {
      // Conversion, candidate navigation, Commit and Cancel are mapped only
      // while a preedit or the candidate window exists.
      *eaten = TRUE;
    }
    if (bracket_composition_ && !*eaten) {
      // Unclaimed navigation keys may never reach OnKeyDown. Finalize here
      // before allowing the original key through, without moving the caret
      // again after the app handles it.
      BracketEditSession::Finish(*this, context, client_id_, false);
      if (bracket_composition_) {
        *eaten = TRUE;
        bracket_test_context_ = context;
        bracket_test_key_ = wParam;
      }
    }
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::OnTestKeyDown", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::OnTestKeyDown", E_FAIL);
    return E_FAIL;
  }
}

STDMETHODIMP TextService::OnTestKeyUp(ITfContext* context, WPARAM wParam, LPARAM lParam,
                                      BOOL* eaten) {
  AZOOKEY_ASSERT_UI_THREAD();
  UNREFERENCED_PARAMETER(context);
  UNREFERENCED_PARAMETER(lParam);
  if (!eaten) return E_INVALIDARG;
  if (wParam == VK_SPACE) EndProofreadPress(/*released=*/true);
  *eaten = FALSE;
  return S_OK;
}

STDMETHODIMP TextService::OnKeyDown(ITfContext* context, WPARAM wParam, LPARAM lParam,
                                    BOOL* eaten) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!eaten) return E_INVALIDARG;
  *eaten = FALSE;
  ForgetDoubleTapUnless(wParam);
  // DEV-1735: the same key handled again after committing the selection keeps
  // the outer press's trace and key_path record.
  const bool retyped = std::exchange(retyping_after_commit_, false);
  const bool replayed = std::exchange(replaying_key_, false) || retyped;
  ProofreadPressKey proofread_key = BeginProofreadPressKey(wParam, /*probe=*/false, replayed);
  struct TraceReset {
    TextService& service;
    std::string previous_id;
    std::chrono::steady_clock::time_point previous_start;
    bool previous_active;
    ~TraceReset() {
      service.active_key_trace_id_ = std::move(previous_id);
      service.active_key_trace_start_ = previous_start;
      service.active_key_trace_active_ = previous_active;
    }
  } trace_reset{*this, std::move(active_key_trace_id_), active_key_trace_start_,
                active_key_trace_active_};
  // DEV-1637: the answer this key leaves with, on every return path.
  struct KeyPathRecord {
    TextService& service;
    ITfContext* context;
    WPARAM key;
    LPARAM key_data;
    const BOOL* eaten;
    bool skip;
    const ProofreadPressKey& proofread_key;
    ~KeyPathRecord() {
      if (skip) return;
      service.NoteKeyLeftToApp(context, key, *eaten);
      // A press that ended while this key ran, as by a focus change inside an
      // edit session, stays ended, whatever answer the key gave.
      if (service.proofread_press_ends_ == proofread_key.ends)
        service.NoteProofreadPress(key, *eaten ? ProofreadPress::Taken : ProofreadPress::Left);
      service.NoteDoubleTapKeySeen(key, key_data);
      service.LogKeyPath("key", context, key, *eaten);
      if (service.state_log_) service.LogState(context);
    }
  } key_path_record{*this, context, wParam, lParam, eaten, retyped, proofread_key};
  if (!retyped) {
    app_edit_key_passed_ = false;
    tip_edit_session_ran_ = false;
  }
  // DEV-1928: whether this key starts the input, on every return path.
  struct FirstKeyCarryRecord {
    TextService& service;
    bool had_input;
    const BOOL* eaten;
    ~FirstKeyCarryRecord() { service.TrackFirstKeyCarry(had_input, *eaten); }
  } first_key_carry_record{
      *this, !batch_raw_romaji_.empty() || !preedit_kana_.empty() || romaji_.HasPending(), eaten};
  // DEV-1938: a key that decides on the candidate window, on any path, leaves
  // no prediction window up while that window is awaited or shown.
  struct PredictionForCandidateWindowRecord {
    TextService& service;
    ~PredictionForCandidateWindowRecord() { service.HidePredictionForCandidateWindow(); }
  } prediction_for_candidate_window_record{*this};
  active_key_trace_active_ = true;
  if (retyped) {
    active_key_trace_id_ = trace_reset.previous_id;
    active_key_trace_start_ = trace_reset.previous_start;
  } else {
    active_key_trace_id_ = NewTraceIdNoThrow();
    active_key_trace_start_ = std::chrono::steady_clock::now();
    TraceKeyDown(active_key_trace_id_);
  }
  const bool bracket_claimed =
      bracket_test_context_ == context && bracket_test_context_ && bracket_test_key_ == wParam;
  bracket_test_context_ = nullptr;
  const bool input_at_press = !final_punctuation_hold_ && ShowsInputOrCandidates();
  // A mark kept for this key ends with it, on every return path, wrapped or not.
  // Where the wrap ended it, this only lets go of it.
  struct KeptMarkRecord {
    TextService& service;
    std::shared_ptr<TipRangeComposition> outer;
    ~KeptMarkRecord() {
      const auto kept = std::exchange(service.proofread_wrap_mark_, std::move(outer));
      if (!kept || service.proofread_mark_ != kept) return;
      try {
        service.EndProofreadMark();
      } catch (...) {
        LogComBoundaryException("TextService::OnKeyDown", E_FAIL);
      }
    }
  } kept_mark_record{*this, std::exchange(proofread_wrap_mark_, nullptr)};
  try {
    // DEV-2733: as in OnTestKeyDown, for a host that did not probe this key.
    if (HoldsShownFirstKey()) {
      CommitHeldFirstKey();
      first_key_carry_record.had_input =
          !batch_raw_romaji_.empty() || !preedit_kana_.empty() || romaji_.HasPending();
    }
    proofread_wrap_mark_ = EndAwaitedProofreadMarkBeforeKey(context, wParam, lParam);
    if (LostProofreadWrapMark()) {
      *eaten = TRUE;
      return S_OK;
    }
    // Section 7.3: another key ends the wait for the final request; the held
    // Enter commits the surface shown now, before this key is tracked (so a
    // Backspace right after it still finds the commit's undo window) and handled.
    // A character key waits with it and runs after the commit (DEV-1794).
    if (HoldsKeyForFinalPunctuation(context, wParam, lParam)) {
      // A key replayed from the window wait was tracked when pressed; it keeps
      // that, and the marker its replay set does not outlive this return.
      const bool tracked = typo_test_key_context_ == context && typo_test_key_ == wParam;
      typo_test_key_context_ = nullptr;
      HoldWindowWaitingKey(context, wParam, lParam, tracked);
      *eaten = TRUE;
      return S_OK;
    }
    if (LeavesFinalPunctuationHold(context, wParam)) {
      LogKeyPathHold("kept", "key_down");
      return S_OK;
    }
    if (final_punctuation_hold_) ResolveFinalPunctuationHold("key_down");
    if (typo_test_key_context_ != context || typo_test_key_ != wParam) {
      TrackTypoKey(context, wParam);
      TrackUndoKey(context, wParam);
      TrackCommitUndoKey(wParam, lParam);
    }
    typo_test_key_context_ = nullptr;
    // A commit a later edit session finished, without a key, drops the keys
    // that waited for its retry (DEV-1750).
    if (!committing_) {
      retry_waiting_keys_.clear();
      retry_waiting_drop_logged_ = false;
    }
    // A new key in the same context means the host kept input focus. If the
    // key belongs to another context, finish the old text before using it.
    if (!terminated_composition_surface_.empty() && !committing_) {
      if (wParam == VK_ESCAPE && SameComIdentity(context, active_context_)) {
        ClearTextStateForLifecycle();
        *eaten = TRUE;
        return S_OK;
      }
      if (SameComIdentity(context, active_context_)) {
        // Spec §4.3 (DEV-2356): after the focus cleanup's retry, the key is
        // consumed only when the TIP wrote back text the app had cleared, by
        // the commit retried before it or by this cleanup. Text the app kept
        // leaves the key to be typed.
        const bool restored_before = std::exchange(terminated_text_restored_, false);
        const bool consume_after_retry = terminated_focus_cleanup_pending_;
        CleanupForLifecycleLoss(active_context_, /*release_active_context=*/false,
                                LifecycleCleanupFailurePolicy::PreserveComposition);
        const bool restored = std::exchange(terminated_text_restored_, false) || restored_before;
        if (!terminated_composition_surface_.empty() || (consume_after_retry && restored)) {
          *eaten = TRUE;
          return S_OK;
        }
      } else {
        CleanupForLifecycleLoss(active_context_, /*release_active_context=*/true,
                                LifecycleCleanupFailurePolicy::PreserveComposition);
        if (!terminated_composition_surface_.empty()) {
          *eaten = TRUE;
          return S_OK;
        }
      }
    }
    ResolveCarriedInput(context);
    ReprobeInputScopeFieldBeforeKey(context, wParam);
    // Input-style-spec §2: a composition keeps the style it started with; a key
    // typed without input takes the current setting.
    if (!HasCompositionInput()) composition_input_style_ = local_settings_.InputStyleSnapshot();
    // Spec §3.7: a space whose lock was not granted is inserted again once,
    // before this key, which is then handled as usual. The probe does it, as
    // it finishes Unicode input, so a key the app takes lands after the space.
    // A disabled context drops it, so it never lands after a later key.
    if (const HRESULT space_hr = ResolvePendingFullWidthSpace(context); FAILED(space_hr))
      return space_hr;
    if (azookey::tsf::IsContextKeyboardDisabled(context)) {
      LogKeyPassthroughOnce(/*keyboard_disabled=*/true);
      return S_OK;
    }
    const uint32_t modifiers = CurrentKeyModifiers();
    const OpenCloseKeyAction open_close = ClassifyOpenCloseKey(
        static_cast<uint32_t>(wParam), modifiers, local_settings_.ConvertKeysActionSnapshot());
    const bool toggle_open = open_close != OpenCloseKeyAction::None;
    const bool takes_proofread_key = IsProofreadKey(wParam, modifiers) &&
                                     TakesProofreadKey(context, input_at_press, proofread_key);
    if ((!keyboard_open_ && !toggle_open) ||
        (alnum_mode_ && !toggle_open && wParam != VK_OEM_ATTN)) {
      LogKeyPassthroughOnce();
      return S_OK;
    }
    if (takes_proofread_key) {
      // A held key is consumed without opening a session for each repeat, and so
      // is one that a newer press, typed inside it, came before.
      const bool opens = proofread_key.answer == ProofreadPress::None &&
                         proofread_press_ == ProofreadPress::None && (lParam & kKeyWasDown) == 0;
      AnswerProofreadPress(proofread_key, ProofreadPress::Taken);
      if (opens) StartProofreadSession(context);
      *eaten = TRUE;
      return S_OK;
    }
    if (candidate_ui_.IsShowingPredictions() && SameComIdentity(context, active_context_) &&
        (modifiers & (core::kModifierCtrl | core::kModifierAlt | core::kModifierWin)) == 0) {
      if (wParam == VK_ESCAPE) {
        ClearPrediction();
        // While typing, Esc also cancels the input in the same press (DEV-1649):
        // fall through to the Cancel handling below. A window left over with no
        // input is only closed, and so is one shown while a commit is pending
        // retry: falling through there would commit instead of cancel.
        if (committing_ || (preedit_kana_.empty() && !romaji_.HasPending())) {
          *eaten = TRUE;
          return S_OK;
        }
      }
      if (wParam == VK_TAB &&
          (modifiers & (core::kModifierCtrl | core::kModifierAlt | core::kModifierWin)) == 0) {
        const size_t index = (modifiers & core::kModifierShift) != 0 ? 1 : 0;
        if (index < shown_predictions_.size()) {
          *eaten = TRUE;  // OnTestKeyDown already claimed this Tab, even if it became stale.
          const HRESULT hr = AcceptPrediction(context, index);
          return hr == E_OUTOFMEMORY ? hr : S_OK;
        }
      }
    }
    if (EatsTabWhileAwaitingCandidateWindow(context, wParam, modifiers)) {
      *eaten = TRUE;
      return S_OK;
    }
    // Normally OnTestKeyDown already ended Unicode input for this key; this
    // covers hosts that call OnKeyDown without the probe.
    if (const HRESULT finish_hr = FinishUnicodeInputBeforeKey(context, wParam, modifiers);
        FAILED(finish_hr))
      return finish_hr;
    // DEV-1813 (legacy-parity-spec §1.2): while the window query Space sent is
    // unanswered, the keys the window would take wait for it and replay in
    // order once it opens. A wait that ended without a key replays first.
    // The Enter an off key sends commits what is shown (spec §4.2) and is no
    // typed key: it neither waits nor replays, and the waiting keys are
    // dropped. Esc and the off keys drop them before anything replays them.
    // Keys carried to a document that had no context until now (DEV-2886) have
    // no active context; ResolveCarriedInput above let them stay for this one.
    const bool waiting_for_window = AwaitingCandidateWindow();
    const bool waits = SameComIdentity(context, active_context_)
                           ? waiting_for_window || !window_waiting_keys_.empty()
                           : !active_context_ && !window_waiting_keys_.empty();
    const WindowWaitKey wait_key =
        !commit_before_close_ && waits
            ? ClassifyWindowWaitKey(wParam, lParam, modifiers, open_close)
            : WindowWaitKey::Pass;
    if (commit_before_close_ || wait_key == WindowWaitKey::Drop) window_waiting_keys_.clear();
    {
      // The sessions below may move the focus and the input with it. This key
      // was typed after the waiting keys and before those an outer replay has
      // left, so it moves between them (DEV-2886).
      const ReplayingKeys this_key{replaying_window_keys_};
      const uint64_t epoch = lifecycle_epoch_;
      const uint64_t moves = replaying_window_key_moves_;
      if (wait_key == WindowWaitKey::Hold) {
        RetryWaitingKey key{ComIdentity(context), wParam, lParam, {}, /*tracked=*/true};
        if (TipGetKeyboardState(key.key_state.data()))
          replaying_window_keys_.insert(replaying_window_keys_.begin(), key);
      }
      HRESULT hr = S_OK;
      // A Host lost after the query was sent leaves no answer and no deadline
      // (the query waits for the reconnect): the local candidates open the
      // window instead, as any key did before the keys were held.
      if (wait_key != WindowWaitKey::Drop && !commit_before_close_ && core_input_active_ &&
          waiting_for_window && IpcHostUnavailable() && active_context_) {
        // A resized first segment takes the local candidates of its reading
        // (segment-editing-spec §5.2).
        hr = AwaitingSegmentCandidates() ? OpenLocalSegmentCandidates(active_context_)
                                         : OpenLocalCandidateWindow(active_context_);
      }
      // Keys carried here run after the input they follow is asked to show, as at
      // a switch: a held Space waits for its window in this context.
      if (!active_context_ && epoch == lifecycle_epoch_ && !window_waiting_keys_.empty())
        hr = RequestPreeditUpdate(context);
      if (hr != E_OUTOFMEMORY && epoch == lifecycle_epoch_ && !window_waiting_keys_.empty() &&
          !final_punctuation_hold_ && !AwaitingCandidateWindow())
        hr = ReplayWindowWaitingKeys(active_context_);
      if (wait_key == WindowWaitKey::Hold && moves != replaying_window_key_moves_) {
        *eaten = TRUE;
        return S_OK;
      }
      if (hr == E_OUTOFMEMORY) return hr;
    }
    if (wait_key == WindowWaitKey::Hold && AwaitingCandidateWindow()) {
      HoldWindowWaitingKey(context, wParam, lParam);
      *eaten = TRUE;
      return S_OK;
    }
    // DEV-1845: eaten, doing nothing, as the probe answered. So is a repeat of
    // the Ctrl+Backspace that undid a commit (commit-undo-spec §3).
    if (ConsumesCompositionEditChord(context, wParam, modifiers) ||
        ConsumesUndoKeyRepeat(context, wParam, lParam)) {
      *eaten = TRUE;
      return S_OK;
    }
    // Ctrl chords reach the IME only when they map to an implemented action.
    // Ctrl+Backspace while a commit waits for its retry stays the app's, as
    // before M69 (commit-undo-spec §3, §4.2 item 4).
    if (const auto chord =
            MapTipKey(wParam, modifiers, !preedit_kana_.empty() || romaji_.HasPending(),
                      candidate_ui_.IsShowing(), UnicodeInputActive());
        HasSystemModifier(modifiers) &&
        (!chord || (committing_ && IsActionKey(chord, core::UserAction::UndoCommit))) &&
        !(committing_ && !terminated_composition_surface_.empty()))
      return S_OK;

    if (committing_) {
      ITfContext* retry_context = commit_context_ ? commit_context_ : active_context_;
      // Segment-editing-spec §4: an off key commits the text shown whole, the
      // remaining reading with the first segment.
      if (commit_before_close_) CommitPendingSegmentAsWhole();
      const HRESULT retry_hr = retry_context ? RequestCommitEditSession(retry_context) : E_FAIL;
      if (retry_hr == E_OUTOFMEMORY) return retry_hr;
      if (completed_partial_commit_) {
        // Segment-editing-spec §6.2: the first segment is committed; the
        // remaining reading stays and asks for its candidates only now.
        if (const HRESULT finish_hr = FinishPartialCommit(retry_context);
            finish_hr == E_OUTOFMEMORY)
          return finish_hr;
        *eaten = TRUE;
        return ReplayRetryWaitingKeys(context, wParam, lParam, proofread_key);
      }
      if (SUCCEEDED(retry_hr)) {
        preedit_kana_.clear();
        romaji_.Reset();
        input_state_ = input_state_.Reset();
        core_marked_surface_.clear();
        ClearBatchState();
        *eaten = TRUE;
        // The Enter an off click sends is no key: the waiting keys are dropped.
        if (commit_before_close_) {
          retry_waiting_keys_.clear();
          return S_OK;
        }
        return ReplayRetryWaitingKeys(context, wParam, lParam, proofread_key);
      } else {
        // Keep queued commit and preserved preedit isolated from new input;
        // the key waits for the retry instead (DEV-1750).
        if (!commit_before_close_) HoldRetryWaitingKey(context, wParam, lParam);
        *eaten = TRUE;
        return S_OK;
      }
    }

    if (reconversion_list_) {
      if (wParam == VK_ESCAPE) {
        ClearReconversionState();
        *eaten = TRUE;
        return S_OK;
      }
      if (wParam == VK_UP || wParam == VK_DOWN) {
        (void)candidate_ui_.MoveSelection(wParam == VK_DOWN ? 1 : -1);
        *eaten = TRUE;
        return S_OK;
      }
      // Pages and digits as in every candidate list (legacy-parity-spec §1.4).
      if (const auto list_key = ReconversionListPageOrDigit(wParam, modifiers)) {
        if (list_key->by_page) {
          (void)candidate_ui_.MovePage(list_key->action == core::UserAction::Down);
        } else if (const int index = candidate_ui_.DigitTarget(list_key->digit); index >= 0) {
          // A digit the current page has no candidate for does nothing.
          (void)CompleteReconversionSelection(static_cast<size_t>(index));
        }
        *eaten = TRUE;
        return S_OK;
      }
      if (wParam == VK_RETURN) {
        (void)CompleteReconversionSelection(
            static_cast<size_t>(std::max(0, candidate_ui_.GetSelected())));
        *eaten = TRUE;
        return S_OK;
      }
      proofread_wrap_mark_ = ClearReconversionBeforeKey(context, wParam, lParam);
      if (LostProofreadWrapMark()) {
        *eaten = TRUE;
        return S_OK;
      }
    }
    // Before reconversion and the character-form cycle, which Convert and
    // NonConvert give up under convertKeysAction "imeOnOff" (spec §3.1.1).
    if (open_close != OpenCloseKeyAction::None) {
      // The kana key keeps its usual effect; a double tap also opens the M16
      // prompt window (legacy-parity-spec §4.1).
      const auto double_tap = wParam == core::vk::kDbeHiragana
                                  ? TakeDoubleTap(wParam, lParam, modifiers)
                                  : std::nullopt;
      const HRESULT hr = HandleOpenCloseKey(open_close, wParam, context);
      if (SUCCEEDED(hr)) *eaten = TRUE;
      if (double_tap && SUCCEEDED(hr)) BeginMagicConversion(context, *double_tap);
      return hr == E_UNEXPECTED ? S_OK : hr;
    }
    // Spec §3.7: decided before the map, where Idle's Space is a pass-through.
    // The Space is consumed whether the space is inserted, waits or is dropped.
    if (InsertsFullWidthSpace(context, wParam, modifiers)) {
      const HRESULT space_hr = InsertFullWidthSpace(context, /*retry=*/false);
      *eaten = TRUE;
      return space_hr == E_OUTOFMEMORY ? space_hr : S_OK;
    }
    if (wParam == VK_CONVERT && modifiers == 0 && !composition_ && preedit_kana_.empty() &&
        context) {
      const HRESULT reconversion_hr = StartSelectionReconversion(context);
      LogReconversion("convert_key", reconversion_hr == S_OK ? "started" : "not_started",
                      reconversion_hr);
      if (reconversion_hr == S_OK)
        *eaten = TRUE;
      else
        EndProofreadMark();
      return reconversion_hr == E_OUTOFMEMORY ? reconversion_hr : S_OK;
    }

    const auto mode_key =
        MapTipKey(wParam, modifiers, !preedit_kana_.empty() || romaji_.HasPending(),
                  candidate_ui_.IsShowing(), UnicodeInputActive());
    // M18 actions act outside the composition, so they run here whichever
    // path (core or legacy) the key would otherwise take.
    if (IsActionKey(mode_key, core::UserAction::ToggleDebugWindow)) {
      if (!ClaimsDebugWindowKey(context)) return S_OK;
      // A registered preserved key already delivered this press to
      // OnPreservedKey; toggling again here would undo it.
      if (!debug_preserved_key_registered_) ToggleDebugWindow();
      *eaten = TRUE;
      return S_OK;
    }
    if (IsActionKey(mode_key, core::UserAction::Forget)) {
      if (!ClaimsForgetKey(context)) return S_OK;
      ForgetLastCommit(context);
      *eaten = TRUE;
      return S_OK;
    }
    if (IsActionKey(mode_key, core::UserAction::UndoCommit)) {
      if (!ClaimsCommitUndoKey(context)) return S_OK;
      // DEV-1928: the input put back is no first key a focus change carries.
      first_key_carry_record.had_input = true;
      const HRESULT undo_hr = UndoLastCommit(context, modifiers, eaten);
      return undo_hr == E_OUTOFMEMORY ? undo_hr : S_OK;
    }
    if (IsActionKey(mode_key, core::UserAction::ToggleAlnum)) {
      // Two presses toggle twice, back to the mode the user was in, and a
      // double tap also opens the M16 prompt window (legacy-parity-spec §4.1).
      const auto double_tap = TakeDoubleTap(wParam, lParam, modifiers);
      CleanupForLifecycleLoss(active_context_, /*release_active_context=*/false,
                              LifecycleCleanupFailurePolicy::PreserveComposition);
      if (composition_ || committing_) {
        *eaten = TRUE;
        return S_OK;
      }
      NoteUserInputModeSwitch();
      alnum_mode_ = !alnum_mode_;
      character_form_cycle_state_.reset();
      recent_character_form_commit_.reset();
      UpdateInputModeLangBar();
      *eaten = TRUE;
      if (double_tap) BeginMagicConversion(context, *double_tap);
      return S_OK;
    }
    if (IsActionKey(mode_key, core::UserAction::ToggleHiraKata)) {
      // A second composition must not start over one that is still to end.
      if (AwaitsProofreadMarkEnd(context)) {
        *eaten = TRUE;
        return S_OK;
      }
      const auto tip_selection = proofread_selection_;
      // The application's calls may move the focus or deactivate the TIP
      // meanwhile, and what that dropped must not come back.
      const uint64_t epoch = lifecycle_epoch_;
      const auto previous_cycle = character_form_cycle_state_;
      const auto cycle = CharacterFormEditSession::CycleSelection(
          context, client_id_, previous_cycle, tip_selection.Get());
      if (epoch == lifecycle_epoch_) character_form_cycle_state_ = cycle.state;
      if (cycle.applied || cycle.consume_key) {
        if (epoch == lifecycle_epoch_) recent_character_form_commit_ = cycle.recent;
        // Unless the application's calls meanwhile dropped or replaced it.
        if (cycle.tip_selection && proofread_selection_ == tip_selection)
          proofread_selection_ = cycle.tip_selection;
        *eaten = TRUE;
        return S_OK;
      }
      if (cycle.status == S_FALSE && recent_character_form_commit_) {
        const auto previous = *recent_character_form_commit_;
        const auto recent =
            CharacterFormEditSession::CycleRecentCommit(context, client_id_, previous);
        if (epoch == lifecycle_epoch_) recent_character_form_commit_ = recent.state;
        *eaten = recent.consume_key ? TRUE : FALSE;
        return recent.consume_key || recent.status == S_FALSE ? S_OK : recent.status;
      }
      *eaten = FALSE;
      return cycle.status == E_OUTOFMEMORY ? cycle.status : S_OK;
    }

    recent_character_form_commit_.reset();

    // Spec §3.6: Unicode input and the emoji query take F6-F10 and do nothing.
    if (CommitFormFor(mode_key) && (UnicodeInputActive() || emoji_mode_ != EmojiMode::Inactive)) {
      *eaten = TRUE;
      return S_OK;
    }

    // Input-style-spec §4.1: a key of the kana table is decided here, as the
    // probe decides it, ahead of the key map, the emoji entry, bracket pairing
    // and the symbol table. Over the candidate window the key starts the next
    // input (spec §2).
    const auto kana_key =
        LookupKanaKey(wParam, lParam, modifiers,
                      KanaInputStyleForKey(candidate_ui_.IsShowing() || ShowsClosedSelection()));
    const auto kana = kana_key ? std::optional(kana_key->kana) : std::nullopt;
    if (!HasSystemModifier(modifiers) && !UnicodeInputActive()) {
      bool emoji_handled = false;
      // A mark kept for the key was kept for a bracket, whatever is set since.
      const HRESULT emoji_hr = proofread_wrap_mark_ ? S_OK
                                                    : HandleEmojiKey(context, wParam, lParam, eaten,
                                                                     false, emoji_handled, kana);
      if (emoji_handled) core_input_active_ = false;
      if (FAILED(emoji_hr) || emoji_handled) return emoji_hr;
      bool bracket_handled = false;
      const HRESULT bracket_hr =
          HandleBracketKey(context, wParam, lParam, eaten, false, bracket_handled, kana);
      if (bracket_handled) core_input_active_ = false;
      if (bracket_claimed && !*eaten) {
        *eaten = TRUE;
        return bracket_hr == E_OUTOFMEMORY ? bracket_hr : S_OK;
      }
      if (FAILED(bracket_hr) || bracket_handled) return bracket_hr;
    }
    // The settings may have changed since the mark was kept for a bracket. No
    // input starts over it: it ends here, and the key with it.
    if (proofread_wrap_mark_) {
      *eaten = TRUE;
      return S_OK;
    }

    struct PreeditRollbackState {
      std::string preedit;
      core::RomajiKanaConverter romaji;
      bool candidate_window_visible{false};
      int selected_candidate_idx{0};
      std::vector<TipCandidate> shown_candidates;
      std::optional<std::string> closed_selection_reading;
      std::vector<TipCandidate> cached_candidates;
      bool candidate_window_show_pending{false};
      std::string batch_raw_romaji;
      bool batch_query_in_progress{false};
      std::vector<ipc::BatchConversionSegment> batch_segments;
      std::wstring batch_notice;
      std::vector<size_t> segment_selections;
      size_t segment_cursor{0};
      std::string live_display_reading;
      std::string live_display_surface;
    };
    auto capture_preedit_rollback_state = [&]() {
      PreeditRollbackState state;
      state.preedit = preedit_kana_;
      state.romaji = romaji_;
      state.candidate_window_visible = candidate_ui_.IsShowing();
      state.selected_candidate_idx = selected_candidate_idx_;
      state.shown_candidates = shown_candidates_;
      state.closed_selection_reading = closed_selection_reading_;
      state.batch_raw_romaji = batch_raw_romaji_;
      state.batch_query_in_progress = batch_query_in_progress_;
      state.batch_segments = shown_batch_segments_;
      state.batch_notice = shown_batch_notice_;
      state.segment_selections = batch_segment_selections_;
      state.segment_cursor = batch_segment_cursor_;
      state.live_display_reading = live_display_reading_;
      state.live_display_surface = live_display_surface_;
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        state.cached_candidates = candidates_;
        state.candidate_window_show_pending = candidate_window_show_pending_;
      }
      return state;
    };
    auto restore_preedit_state = [&](const PreeditRollbackState& state) {
      preedit_kana_ = state.preedit;
      romaji_ = state.romaji;
      selected_candidate_idx_ = state.selected_candidate_idx;
      shown_candidates_ = state.shown_candidates;
      closed_selection_reading_ = state.closed_selection_reading;
      batch_raw_romaji_ = state.batch_raw_romaji;
      batch_query_in_progress_ = state.batch_query_in_progress;
      shown_batch_segments_ = state.batch_segments;
      shown_batch_notice_ = state.batch_notice;
      batch_segment_selections_ = state.segment_selections;
      batch_segment_cursor_ = state.segment_cursor;
      live_display_reading_ = state.live_display_reading;
      live_display_surface_ = state.live_display_surface;
      live_carries_.clear();
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_ = state.cached_candidates;
        candidate_window_show_pending_ = state.candidate_window_show_pending;
      }
      if (state.candidate_window_visible && !state.shown_candidates.empty()) {
        const auto items = BuildCandidateViews(state.shown_candidates);
        const RECT anchor = CompositionAnchorRect();
        candidate_ui_.BeginUI(thread_mgr_, anchor, items, state.selected_candidate_idx,
                              state.batch_notice);
      } else {
        candidate_ui_.EndUI();
      }
    };
    auto request_preedit_update_or_restore_on_oom =
        [&](const PreeditRollbackState& rollback_state) -> HRESULT {
      const HRESULT update_hr = RequestPreeditUpdate(context);
      if (update_hr == E_OUTOFMEMORY) {
        restore_preedit_state(rollback_state);
        return update_hr;
      }
      return S_OK;
    };

    // DEV-1735: a key typed while the candidate window is shown commits the
    // highlight (every segment of a batch) like Enter, then is handled as the
    // first key of the next composition. While a refused commit waits for its
    // retry the key waits too and is replayed after it (DEV-1750).
    auto commit_selection = [&]() -> HRESULT {
      const HRESULT commit_hr = CommitSelected(context);
      if (FAILED(commit_hr)) return commit_hr;
      *eaten = TRUE;
      if (!committing_) return S_OK;
      HoldRetryWaitingKey(context, wParam, lParam);
      return S_FALSE;
    };
    auto commit_selection_then_retype = [&]() -> HRESULT {
      const HRESULT commit_hr = commit_selection();
      if (commit_hr != S_OK) return FAILED(commit_hr) ? commit_hr : S_OK;
      // The key starts the next composition, so the commit is no undo target
      // (commit-undo-spec §4.1).
      DropCommitUndoTarget("next_composition");
      // One retype at most: a commit that left the window shown must not loop.
      if (retyped) return S_OK;
      // The key was already tracked for typo and undo above.
      typo_test_key_context_ = context;
      typo_test_key_ = wParam;
      retyping_after_commit_ = true;
      return OnKeyDown(context, wParam, lParam, eaten);
    };
    // Input-style-spec §2: a key the current setting reads otherwise than the
    // composition's style commits what the window shows (as typing over it
    // does, segment-editing-spec §4) and is typed again without input, on the
    // core path as on the TIP's own.
    auto commit_shown_then_retype = [&]() -> HRESULT {
      if (!core_input_active_ || input_state_.kind() != core::InputStateKind::Selecting)
        return commit_selection_then_retype();
      const HRESULT commit_hr = ApplyInputStateResult(context, CommitShownSegmentResult());
      if (FAILED(commit_hr)) return commit_hr;
      *eaten = TRUE;
      if (committing_) {
        HoldRetryWaitingKey(context, wParam, lParam);
        return S_OK;
      }
      DropCommitUndoTarget("next_composition");
      if (retyped) return S_OK;
      typo_test_key_context_ = context;
      typo_test_key_ = wParam;
      retyping_after_commit_ = true;
      return OnKeyDown(context, wParam, lParam, eaten);
    };

    const HRESULT corrected_hr = ApplyPendingCorrectedReading(context);
    if (FAILED(corrected_hr)) return corrected_hr;
    const bool cand_visible = candidate_ui_.IsShowing();
    const bool has_preedit = !preedit_kana_.empty() || romaji_.HasPending();
    const bool unicode_active = UnicodeInputActive();
    auto key_event = kana_key ? std::optional(KanaKeyEvent(*kana_key, modifiers, cand_visible))
                              : MapTipKey(wParam, modifiers, has_preedit, cand_visible,
                                          unicode_active, ResizesSegments());
    const bool unicode_routed = UnicodeInputRouted(key_event, has_preedit, cand_visible);
    // A kana key's 、 。 take the explicit punctuation path; its other kana join
    // the reading as they are (kana_text).
    const auto composition_symbol =
        kana_key ? KanaPunctuationSymbol(kana_key->kana)
                 : TypedCompositionSymbol(wParam, lParam, BatchRomajiTakesSymbol());
    const auto decimal_digit =
        kana_key ? std::nullopt : TypedDecimalDigit(wParam, lParam, modifiers);
    const auto kana_text = composition_symbol ? std::nullopt : kana;
    using core::UserAction;
    if (IsActionKey(key_event, UserAction::StartUnicodeInput) && !unicode_routed) return S_OK;
    // Spec §3.6 (DEV-1812): F6-F10 commit the reading in one form from every
    // path that holds one (core, batch, number rewriter, the rewriter window).
    // A resized first segment commits that segment alone (segment-editing-spec §6.1).
    if (const auto form = CommitFormFor(key_event)) {
      *eaten = TRUE;
      const HRESULT form_hr = ResizingSegment()
                                  ? CommitFirstSegmentInForm(context, *form, *key_event)
                                  : CommitReadingInForm(context, *form);
      return form_hr == E_OUTOFMEMORY ? form_hr : S_OK;
    }
    core::RomajiKanaConverter input_romaji = romaji_;
    auto input_table = batch_romaji_table_;
    if (!has_preedit && batch_raw_romaji_.empty()) {
      input_table = local_settings_.RomajiSnapshot();
      input_romaji = {};
      input_romaji.SetCustomTable(input_table);
    }
    std::optional<char> custom_input;
    if (!kana_key && !unicode_active && !HasSystemModifier(modifiers) &&
        (!key_event || key_event->action == UserAction::Input)) {
      if (composition_symbol && input_romaji.CanContinueCustomWith(composition_symbol->raw))
        custom_input = composition_symbol->raw;
      else
        custom_input = CurrentCustomRomajiCharacter(wParam, lParam, input_romaji);
      if (!custom_input)
        custom_input = CurrentNSeparatorCharacter(wParam, lParam, input_romaji, batch_raw_romaji_,
                                                  batch_romaji_table_);
    }
    if (custom_input && !key_event)
      key_event = core::UserActionEvent{UserAction::Input, 0, modifiers, 0};
    const bool is_input = IsActionKey(key_event, UserAction::Input);
    // Input-style-spec §2: a character typed over the window starts the next
    // input, which takes the current setting.
    const TipInputStyle next_input_style = local_settings_.InputStyleSnapshot();
    const bool next_input_restyles = (cand_visible || ShowsClosedSelection()) && is_input &&
                                     next_input_style != composition_input_style_;
    // A key the style gives its meaning (a kana key, a letter, a key of the
    // romaji table, the main `-` the table reads) commits the window and is
    // typed again without input. The other keys carry on over the window as
    // without the change, and so do the numpad keys, which input without a
    // reading would leave to the app; the composition they start takes the
    // current style. A resized segment waiting for its candidates keeps its
    // own handling (CommitShownSegmentResult needs the segment's candidates).
    if (next_input_restyles && !IsNumpadKey(wParam) &&
        !(core_input_active_ && input_state_.awaiting_segment_candidates())) {
      core::RomajiKanaConverter next_romaji;
      next_romaji.SetCustomTable(local_settings_.RomajiSnapshot());
      if ((kana_key && !composition_symbol) || (!kana_key && wParam >= 'A' && wParam <= 'Z') ||
          custom_input || (wParam == VK_OEM_MINUS && IsLongVowelSymbol(composition_symbol)) ||
          (composition_symbol && next_romaji.CanContinueCustomWith(composition_symbol->raw)))
        return commit_shown_then_retype();
    }
    // The typed romaji belongs to the composition the key types into.
    const bool kana_style =
        IsKanaInputStyle(next_input_restyles ? next_input_style : InputStyleForKey());
    if (is_input && !has_preedit && batch_raw_romaji_.empty()) {
      // Capture the latest immutable table only when a new input begins.
      // A watcher reload must not rewrite an existing preedit.
      romaji_ = std::move(input_romaji);
      batch_romaji_table_ = std::move(input_table);
      english_raw_romaji_.clear();
      if (input_state_.kind() == core::InputStateKind::Idle)
        input_state_ = input_state_.WithComposition(std::string{}, romaji_);
    }
    // M60 raw_romaji: record the key as typed. A key that does not end up in
    // the preedit is dropped by the next sync, and EnglishRawRomajiFor sends
    // nothing for romaji that no longer spells the reading. DEV-1734 reads the
    // same romaji for its other readings, so it is recorded whether or not
    // English candidates are on; each request still checks its own setting.
    // Kana input has no typed romaji (input-style-spec §6), not even the
    // numpad's `-`.
    std::optional<char> english_typed;
    if (is_input && !unicode_active && !BatchRomajiEnabled() && !kana_style) {
      if (custom_input)
        english_typed = *custom_input;
      else if (wParam >= 'A' && wParam <= 'Z')
        english_typed = (modifiers & core::kModifierShift) != 0
                            ? static_cast<char>(wParam)
                            : static_cast<char>(std::tolower(static_cast<unsigned char>(wParam)));
      // Only `-` and 、。？！ of the symbols are romaji (M60 §4.1): a digit or
      // another symbol taken into the reading is not recorded, so the romaji
      // no longer spells the reading and none is sent (DEV-1811).
      else if (IsLongVowelSymbol(composition_symbol) || IsExplicitPunctuation(composition_symbol))
        english_typed = composition_symbol->raw;
      if (english_typed) {
        SyncEnglishRawRomaji();
        english_raw_romaji_.push_back(*english_typed);
      }
    }
    // DEV-1735: when this key committed the selection and starts the next
    // composition in the same pass, the commit cleared the composition's romaji
    // table and typed romaji; the key keeps the table and is the only typed
    // romaji so far (M60).
    auto resume_after_commit = [&, composition_table = batch_romaji_table_]() {
      batch_romaji_table_ = composition_table;
      english_raw_romaji_.clear();
      if (english_typed) english_raw_romaji_.push_back(*english_typed);
      if (!next_input_restyles) return;
      // Spec §2: the composition the key starts takes the current style and
      // table, in the core state machine too when nothing is pending there.
      composition_input_style_ = next_input_style;
      batch_romaji_table_ = local_settings_.RomajiSnapshot();
      if (core_input_active_ && !input_state_.pending_romaji().HasPending()) {
        romaji_ = {};
        romaji_.SetCustomTable(batch_romaji_table_);
        input_state_ = input_state_.WithComposition(input_state_.confirmed_kana(), romaji_);
      } else {
        romaji_.SetCustomTable(batch_romaji_table_);
      }
    };
    // M60 §4.1: Space opens the window from a live = false query that can
    // carry English candidates, like the rewriter Space path, instead of the
    // per-key (live) cache that never holds them.
    const bool english_conversion = [&] {
      if (!IsActionKey(key_event, UserAction::StartConversion) || BatchRomajiEnabled() ||
          cand_visible || !EnglishCandidatesEnabled())
        return false;
      // A Backspace right before Space has not been synced by a later key.
      SyncEnglishRawRomaji();
      auto flushed = romaji_;
      return !EnglishRawRomajiFor(preedit_kana_ + flushed.Flush()).empty();
    }();
    // DEV-1734: Space on romaji with an ambiguous "nn" + vowel also asks for the
    // window, so the Host can compare its readings; the per-key cache holds
    // only the typed one.
    const bool ambiguous_conversion = [&] {
      if (english_conversion || !IsActionKey(key_event, UserAction::StartConversion) ||
          BatchRomajiEnabled() || cand_visible)
        return false;
      SyncEnglishRawRomaji();
      auto flushed = romaji_;
      return !AltReadingsFor(preedit_kana_ + flushed.Flush(), kWindowAmbiguousPositions).empty();
    }();
    const int candidate_step = IsActionKey(key_event, UserAction::PrevCandidate) ? -1 : +1;
    // A reading of punctuation alone stays in core with its local candidates;
    // core maps the digits typed into it (DEV-1811).
    const bool standalone_punctuation =
        IsStandalonePunctuation(CurrentPreeditSurface()) ||
        (!has_preedit && !custom_input && IsExplicitPunctuation(composition_symbol));
    // Spec §3.5.1: a punctuation mark that may convert the reading is decided by core
    // even while the number rewriter keeps the other keys on the legacy path. Over the
    // TIP's own selection it follows the candidate, with its window shown or closed.
    const bool punctuation_conversion_key = has_preedit && !cand_visible &&
                                            !ShowsClosedSelection() && !custom_input &&
                                            IsExplicitPunctuation(composition_symbol) &&
                                            local_settings_.PunctuationConversionSnapshot();
    // Ordinary M3-M10 input is decided by core. Batch, emoji, number rewriting
    // and the rewriter Space path keep TIP pre-processing, while standalone
    // punctuation always uses the fixed local candidates in core mode.
    // Unicode input (spec §6.4) lives only in core: its keys never take the
    // legacy pre-processing, even with the number rewriter or batch mode on.
    const bool legacy_path =
        !unicode_routed &&
        (BatchRomajiEnabled() || emoji_mode_ != EmojiMode::Inactive || bracket_composition_ ||
         (!standalone_punctuation && !punctuation_conversion_key &&
          ((number_rewriter_.load(std::memory_order_relaxed) && !custom_input) ||
           english_conversion ||
           (IsActionKey(key_event, UserAction::StartConversion) &&
            (symbol_rewriter_.load(std::memory_order_relaxed) ||
             emoji_rewriter_.load(std::memory_order_relaxed))))));
    if (!legacy_path && !core_input_active_ && !has_preedit && !cand_visible) {
      input_state_ = input_state_.Reset();
      core_marked_surface_.clear();
      core_input_active_ = true;
    }
    if (!legacy_path && !core_input_active_ && punctuation_conversion_key) {
      // The legacy preedit is imported below like a reading typed in core.
      input_state_ = input_state_.Reset();
      core_marked_surface_ = CurrentPreeditSurface();
      core_input_active_ = true;
    }
    if (!legacy_path && core_input_active_ && key_event) {
      input_state_ =
          input_state_.WithLiveConversion(local_settings_.LiveConversionSnapshot())
              .WithPunctuationConversion(local_settings_.PunctuationConversionSnapshot());
      core::UserActionEvent event = *key_event;
      bool supported = true;
      if (event.action == UserAction::Input && unicode_active) {
        // FinishUnicodeInputBeforeKey already ended the buffer for non-hex
        // keys, so only hex digits arrive here.
        if (!IsUnicodeHexKey(wParam, modifiers)) {
          *eaten = TRUE;
          return S_OK;
        }
        event.codepoint = *UnicodeInputCodepoint(wParam, modifiers);
      } else if (event.action == UserAction::Input) {
        if (kana_text) {
          event.codepoint = SingleCodepoint(*kana_text);
        } else if (custom_input) {
          event.codepoint = static_cast<unsigned char>(*custom_input);
        } else if (wParam >= 'A' && wParam <= 'Z') {
          event.codepoint = static_cast<char32_t>(TypedRomajiLetter(wParam, modifiers));
        } else if (IsLongVowelSymbol(composition_symbol)) {
          event.codepoint = U'-';
        } else if (decimal_digit) {
          event.codepoint = static_cast<char32_t>(*decimal_digit);
        } else if (composition_symbol) {
          size_t offset = 0;
          char32_t cp = 0;
          if (core::DecodeNextUtf8(composition_symbol->surface, offset, cp) &&
              offset == composition_symbol->surface.size())
            event.codepoint = cp;
          else
            supported = false;
        } else {
          supported = false;
        }
      }
      if (supported && input_state_.kind() == core::InputStateKind::Idle && has_preedit)
        input_state_ = input_state_.WithComposition(preedit_kana_, romaji_);
      if (supported && (!cand_visible || input_state_.kind() == core::InputStateKind::Selecting)) {
        // The per-key live cache never opens the window: Space asks for the
        // window query instead (DEV-1653).
        const bool opens_window = event.action == UserAction::StartConversion ||
                                  event.action == UserAction::NextCandidate ||
                                  event.action == UserAction::PrevCandidate;
        if ((input_state_.kind() == core::InputStateKind::Composing ||
             input_state_.kind() == core::InputStateKind::Previewing) &&
            !input_state_.awaiting_candidates() && !opens_window) {
          auto cached = CoreCandidatesFromCache();
          if (!cached.empty()) {
            const HRESULT cache_hr = ApplyInputStateResult(
                context, input_state_.HandleCandidatesArrived(std::move(cached)));
            if (FAILED(cache_hr)) return cache_hr;
          }
        }
        // Spec §3.5.1: a punctuation mark waits for the first candidate of the reading.
        if (input_state_.kind() != core::InputStateKind::Selecting) {
          if (const auto reading = input_state_.PunctuationConversionReading(event);
              reading && !PreparePunctuationConversion(*reading) &&
              BeginPunctuationConversionHold(context, event, *reading)) {
            *eaten = TRUE;
            return S_OK;
          }
        }
        // Digits and PageUp / PageDown follow the split an app that draws the
        // list set (legacy-parity-spec §1.4「候補のページ」).
        if (event.action == UserAction::SelectByDigit || event.by_page)
          event.page_starts = candidate_ui_.PageSplit();
        if (event.action == UserAction::SelectByDigit) {
          if (const auto target =
                  core::CandidateByDigit(input_state_.selected_index(), event.digit,
                                         input_state_.candidates().size(), event.page_starts))
            core_commit_selected_index_ = *target;
        }
        // DEV-1735: a character typed while Selecting commits the selection and
        // starts the next composition in the same result.
        const bool continues_after_commit =
            input_state_.kind() == core::InputStateKind::Selecting &&
            (event.action == UserAction::Input || event.action == UserAction::InputAlnum) &&
            !input_state_.PunctuationConversionReading(event);
        // Input-style-spec §4.3: a voicing mark that combines with the last kana
        // of the reading replaces it. The reading without that kana is handed
        // in, so the replacement is an ordinary Input of the combined kana;
        // input_state_ stays as it was for the rollback until the result applies.
        std::optional<core::InputState> voiced_state;
        if (const auto mark = kana_text && event.action == UserAction::Input
                                  ? core::AsVoicingMark(*kana_text)
                                  : std::nullopt;
            mark && !input_state_.pending_romaji().HasPending() &&
            (input_state_.kind() == core::InputStateKind::Composing ||
             input_state_.kind() == core::InputStateKind::Previewing)) {
          auto voiced = core::ApplyVoicingMark(input_state_.confirmed_kana(), *mark);
          if (voiced.replace_bytes > 0) {
            std::string kana_before = input_state_.confirmed_kana();
            kana_before.erase(kana_before.size() - voiced.replace_bytes);
            voiced_state = input_state_.WithComposition(std::move(kana_before));
            event.codepoint = SingleCodepoint(voiced.text);
          }
        }
        const core::InputState& typed_state = voiced_state ? *voiced_state : input_state_;
        auto result = [&] {
          if (event.action != UserAction::Input) return typed_state.HandleEvent(event);
          ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
          return typed_state.HandleEvent(event);
        }();
        const std::string before_backspace =
            event.action == UserAction::Backspace && !romaji_.HasPending() ? preedit_kana_
                                                                           : std::string{};
        // Spec section 3 names Commit (Enter) only; other commits (Ctrl+Shift+U
        // and the like) keep their synchronous path.
        if (event.action == UserAction::Commit &&
            BeginFinalPunctuationHold(context, input_state_, result)) {
          core_commit_selected_index_.reset();
          *eaten = TRUE;
          return S_OK;
        }
        const HRESULT hr = ApplyInputStateResult(context, std::move(result));
        core_commit_selected_index_.reset();
        if (FAILED(hr)) return hr;
        // A refused commit drops the next composition; the key waits for the
        // retry and starts it then (DEV-1750). Ctrl+Shift+U's "U+" is dropped
        // the same way; replayed from Idle with its own Ctrl and Shift it starts
        // Unicode input (DEV-1771).
        if ((continues_after_commit || event.action == UserAction::StartUnicodeInput) &&
            committing_)
          HoldRetryWaitingKey(context, wParam, lParam);
        if (continues_after_commit && !committing_ &&
            input_state_.kind() != core::InputStateKind::Idle &&
            input_state_.kind() != core::InputStateKind::Selecting)
          resume_after_commit();
        if (!before_backspace.empty()) {
          if (CurrentPreeditSurface().empty()) (void)ResolvePrivacy(context, false);
          if (typo_learning_allowed_.load(std::memory_order_relaxed))
            typo_tracker_.BeforeBackspace(before_backspace);
        }
        if (event.action == UserAction::Cancel &&
            input_state_.kind() == core::InputStateKind::Idle) {
          ResetTypoTracking();
          // commit-undo-spec §7: Esc on a put-back input sends no "undo".
          pending_undo_correction_.reset();
        }
        *eaten = TRUE;
        return S_OK;
      }
    }
    const bool drawn_by_core = core_input_active_ && romaji_.HasCustomTable();
    if (legacy_path) {
      // A resized segment's candidate is not the whole input the TIP would commit.
      if (core_input_active_ && input_state_.resizing_segment()) DropClosedSelection();
      core_input_active_ = false;
    }
    // A selection whose window has closed is committed by a character like a shown one.
    const bool selection_shown = cand_visible || ShowsClosedSelection();
    if (IsActionKey(key_event, UserAction::SelectByDigit)) {
      // The n-th candidate of the current page (legacy-parity-spec §1.4).
      const int idx = candidate_ui_.DigitTarget(key_event->digit);
      if (idx >= 0) {
        if (shown_batch_segments_.size() > 1) {
          const auto rollback_state = capture_preedit_rollback_state();
          const auto move_hr = candidate_ui_.MoveSelection(idx - selected_candidate_idx_);
          if (FAILED(move_hr)) return move_hr;
          selected_candidate_idx_ = idx;
          const auto update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
          if (FAILED(update_hr)) return update_hr;
        } else {
          selected_candidate_idx_ = idx;
          const HRESULT commit_hr = CommitSelected(context);
          if (FAILED(commit_hr)) return commit_hr;
        }
      }
      *eaten = TRUE;

    } else if (decimal_digit && !custom_input && !BatchRomajiEnabled() &&
               number_rewriter_.load(std::memory_order_relaxed)) {
      // A digit over the shown window joins the reading (legacy-parity-spec §1.2).
      if (selection_shown && !cand_visible) {
        const HRESULT commit_hr = commit_selection();
        if (commit_hr != S_OK) return FAILED(commit_hr) ? commit_hr : S_OK;
        resume_after_commit();
      }
      const auto rollback_state = capture_preedit_rollback_state();
      if (cand_visible) {
        candidate_ui_.EndUI();
        selected_candidate_idx_ = 0;
      }
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      // The commit above may have ended a kana composition: the next one takes the
      // current style, and in a romaji style the batch keeps the digit as typed.
      if (BatchRomajiEnabled()) {
        batch_raw_romaji_.push_back(*decimal_digit);
        RefreshBatchPreeditSurface();
        batch_query_in_progress_ = false;
        CancelPendingQueriesForLifecycle();
      } else {
        {
          ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
          preedit_kana_ += romaji_.Flush();
        }
        preedit_kana_.push_back(*decimal_digit);
      }
      const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
      if (FAILED(update_hr)) return update_hr;
      if (!BatchRomajiEnabled()) PostQueryCandidates(context, CurrentPreeditSurface());
      *eaten = TRUE;

    } else if (is_input && kana_text) {
      // Input-style-spec §4.4: the kana joins the reading, a voicing mark
      // combining with its last kana (§4.3). The window commits first, as for
      // any other character.
      if (selection_shown) return commit_selection_then_retype();
      const auto rollback_state = capture_preedit_rollback_state();
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      {
        ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
        preedit_kana_ += romaji_.Flush();
      }
      AppendKana(preedit_kana_, *kana_text);
      const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
      if (FAILED(update_hr)) return update_hr;
      PostQueryCandidates(context, CurrentPreeditSurface());
      *eaten = TRUE;

    } else if (is_input && wParam >= 'A' && wParam <= 'Z') {
      if (selection_shown) return commit_selection_then_retype();
      const auto rollback_state = capture_preedit_rollback_state();
      // Always clear stale candidates when the reading changes, not only when
      // the window is visible — otherwise a Space press before the fresh
      // QueryCandidates response arrives snapshots the old cache.
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      if (BatchRomajiEnabled()) {
        batch_raw_romaji_.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(wParam))));
        RefreshBatchPreeditSurface();
        batch_query_in_progress_ = false;
        CancelPendingQueriesForLifecycle();
      } else {
        {
          ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
          preedit_kana_ += romaji_.Feed(TypedRomajiLetter(wParam, modifiers));
        }
      }
      const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
      if (FAILED(update_hr)) return update_hr;
      if (!BatchRomajiEnabled()) PostQueryCandidates(context, CurrentPreeditSurface());
      *eaten = TRUE;

    } else if (is_input && IsLongVowelSymbol(composition_symbol)) {
      // 長音: `-`（主キー・テンキー）を長音符「ー」として preedit に取り込む。主キーは
      // composition が無いときも「ー」で始め、テンキーは写像が composition 中だけ Input にする
      // （spec §3.5、DEV-1811）。候補窓の表示中は選択中の候補を確定し、長音符で次の
      // composition を始める（core の Selecting と同じ、DEV-1735）。
      if (selection_shown) {
        const HRESULT commit_hr = commit_selection();
        if (commit_hr != S_OK) return FAILED(commit_hr) ? commit_hr : S_OK;
        resume_after_commit();
      }
      const auto rollback_state = capture_preedit_rollback_state();
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      if (BatchRomajiEnabled()) {
        batch_raw_romaji_.push_back('-');
        RefreshBatchPreeditSurface();
        batch_query_in_progress_ = false;
        CancelPendingQueriesForLifecycle();
      } else {
        {
          ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
          preedit_kana_ += romaji_.Feed('-');
        }
      }
      const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
      if (FAILED(update_hr)) return update_hr;
      if (!BatchRomajiEnabled()) PostQueryCandidates(context, CurrentPreeditSurface());
      *eaten = TRUE;

    } else if (is_input && custom_input && !composition_symbol &&
               !(wParam >= 'A' && wParam <= 'Z') && wParam != VK_OEM_MINUS &&
               wParam != VK_SUBTRACT) {
      if (selection_shown) return commit_selection_then_retype();
      const auto rollback_state = capture_preedit_rollback_state();
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      if (BatchRomajiEnabled()) {
        batch_raw_romaji_.push_back(*custom_input);
        RefreshBatchPreeditSurface();
        batch_query_in_progress_ = false;
        CancelPendingQueriesForLifecycle();
      } else {
        {
          ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
          preedit_kana_ += romaji_.Feed(*custom_input);
        }
      }
      const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
      if (FAILED(update_hr)) return update_hr;
      if (!BatchRomajiEnabled()) PostQueryCandidates(context, CurrentPreeditSurface());
      *eaten = TRUE;

    } else if (is_input && (composition_symbol || decimal_digit)) {
      // The map leaves Idle digits and numpad symbols to the app; a digit joins
      // the reading half-width (spec section 3.5).
      const OemCompositionSymbol typed =
          composition_symbol ? *composition_symbol
                             : OemCompositionSymbol{*decimal_digit, std::string(1, *decimal_digit)};
      if (selection_shown) {
        const HRESULT commit_hr = commit_selection();
        if (commit_hr != S_OK) return FAILED(commit_hr) ? commit_hr : S_OK;
        resume_after_commit();
      }
      const auto rollback_state = capture_preedit_rollback_state();
      {
        std::lock_guard<std::mutex> lk(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      if (BatchRomajiEnabled()) {
        batch_raw_romaji_.push_back(typed.raw);
        RefreshBatchPreeditSurface();
        batch_query_in_progress_ = false;
        CancelPendingQueriesForLifecycle();
      } else {
        if (custom_input) {
          ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
          preedit_kana_ += romaji_.Feed(*custom_input);
        } else {
          {
            ScopedTracePhase phase(active_key_trace_id_, logging::Phase::RomajiConvert);
            preedit_kana_ += romaji_.Flush();
          }
          preedit_kana_ += typed.surface;
        }
      }
      const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
      if (FAILED(update_hr)) return update_hr;
      if (!BatchRomajiEnabled()) PostQueryCandidates(context, CurrentPreeditSurface());
      *eaten = TRUE;

    } else if (IsActionKey(key_event, UserAction::Backspace)) {
      const auto rollback_state = capture_preedit_rollback_state();
      if (cand_visible) {
        candidate_ui_.EndUI();
        selected_candidate_idx_ = 0;
      }
      if (BatchRomajiEnabled() && !batch_raw_romaji_.empty()) {
        const std::string before_backspace = BatchReadingForConversion();
        core::RomajiKanaConverter before_converter;
        before_converter.SetCustomTable(batch_romaji_table_);
        for (const char key : batch_raw_romaji_) (void)before_converter.Feed(key);
        const bool removed_kana = !before_converter.HasPending();
        {
          std::lock_guard<std::mutex> lk(candidates_mtx_);
          candidates_.clear();
          candidate_window_show_pending_ = false;
        }
        batch_raw_romaji_.pop_back();
        RefreshBatchPreeditSurface();
        batch_query_in_progress_ = false;
        CancelPendingQueriesForLifecycle();
        const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
        if (FAILED(update_hr)) return update_hr;
        if (removed_kana && BatchReadingForConversion() != before_backspace &&
            ResolvePrivacy(context, false).learning_allowed)
          typo_tracker_.BeforeBackspace(before_backspace);
        *eaten = TRUE;
      } else if (romaji_.HasPending()) {
        {
          std::lock_guard<std::mutex> lk(candidates_mtx_);
          candidates_.clear();
          candidate_window_show_pending_ = false;
        }
        romaji_.PopPendingPreview();
        const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
        if (FAILED(update_hr)) return update_hr;
        const std::string reading = CurrentPreeditSurface();
        if (!reading.empty()) PostQueryCandidates(context, reading);
        *eaten = TRUE;
      } else if (!preedit_kana_.empty()) {
        {
          std::lock_guard<std::mutex> lk(candidates_mtx_);
          candidates_.clear();
          candidate_window_show_pending_ = false;
        }
        auto& s = preedit_kana_;
        size_t i = s.size();
        while (i > 0 && (s[i - 1] & 0xC0) == 0x80) --i;
        if (i > 0) --i;
        s.erase(i);
        const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
        if (FAILED(update_hr)) return update_hr;
        const std::string reading = CurrentPreeditSurface();
        if (!reading.empty())
          PostQueryCandidates(context, reading);
        else
          (void)ResolvePrivacy(context, false);
        if (typo_learning_allowed_.load(std::memory_order_relaxed))
          typo_tracker_.BeforeBackspace(rollback_state.preedit);
        *eaten = TRUE;
      }

    } else if (IsActionKey(key_event, UserAction::StartConversion) ||
               IsActionKey(key_event, UserAction::NextCandidate) ||
               IsActionKey(key_event, UserAction::PrevCandidate)) {
      if (BatchRomajiEnabled() && !batch_raw_romaji_.empty()) {
        *eaten = TRUE;
        if (cand_visible) {
          const auto rollback_state = capture_preedit_rollback_state();
          const HRESULT move_hr = candidate_ui_.MoveSelection(candidate_step);
          if (FAILED(move_hr)) return move_hr;
          selected_candidate_idx_ = candidate_ui_.GetSelected();
          const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
          if (FAILED(update_hr)) return update_hr;
        } else if (IsStandalonePunctuation(BatchReadingForConversion())) {
          const std::string reading = BatchReadingForConversion();
          {
            std::lock_guard<std::mutex> lk(candidates_mtx_);
            cached_batch_segments_ = {{reading, StandalonePunctuationCandidates(reading)}};
            cached_batch_notice_.clear();
            candidates_ = BuildTipCandidates(reading, cached_batch_segments_.front().candidates,
                                             false, false);
            if (!ShowsClosedSelection()) shown_candidates_.clear();
            candidate_window_show_pending_ = true;
          }
          ShowCandidateWindowFromCache();
        } else if (const bool host_unavailable = BatchHostUnavailable();
                   batch_query_in_progress_ && !host_unavailable) {
          // Batch conversion is already waiting for a response.  Eat repeated
          // Space presses without re-sending the same request.
        } else if (host_unavailable && (batch_query_in_progress_ ||
                                        ipc_connection_state_.load(std::memory_order_acquire) !=
                                            IpcConnectionState::Degraded)) {
          // No Host to convert with: offer the TIP-local candidates at once
          // instead of leaving the batch waiting (and Enter swallowed) until
          // the Host comes back. A batch that was already waiting when the Host
          // went away is withdrawn first. A Degraded Host still holds the pipe,
          // so the first Space still asks it (its answer is what restores
          // Ready); a second Space while that request waits lands here.
          if (batch_query_in_progress_) {
            CancelPendingQueriesForLifecycle();
            batch_query_in_progress_ = false;
          }
          const std::string reading = BatchReadingForConversion();
          {
            std::lock_guard<std::mutex> lk(candidates_mtx_);
            cached_batch_segments_ = {{reading, BuildLocalFallbackCandidates(reading)}};
            cached_batch_notice_.clear();
            candidates_ = BuildTipCandidates(reading, cached_batch_segments_.front().candidates,
                                             false, false);
            if (!ShowsClosedSelection()) shown_candidates_.clear();
            candidate_window_show_pending_ = true;
          }
          ShowCandidateWindowFromCache();
        } else {
          const std::string reading = BatchReadingForConversion();
          {
            std::lock_guard<std::mutex> lk(candidates_mtx_);
            candidates_.clear();
            // A selection whose window has closed stays shown until the next one opens.
            if (!ShowsClosedSelection()) shown_candidates_.clear();
            candidate_window_show_pending_ = true;
          }
          batch_query_in_progress_ = true;
          PostBatchConversion(reading, batch_raw_romaji_, context);
        }
      } else {
        // Flush any pending romaji so the reading is complete.
        const auto rollback_state = capture_preedit_rollback_state();
        const std::string flushed = romaji_.Flush();
        if (!flushed.empty()) {
          preedit_kana_ += flushed;
          const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
          if (FAILED(update_hr)) return update_hr;
          // Reading changed due to romaji flush; old candidates are now stale.
          // Clear them and query for the updated reading so the candidate window
          // (opened below) reflects the complete input, not the pre-flush state.
          {
            std::lock_guard<std::mutex> lk(candidates_mtx_);
            candidates_.clear();
            candidate_window_show_pending_ = false;
          }
          PostQueryCandidates(context, CurrentPreeditSurface());
          RunBeforeCandidateQueryHook();
        }
        if (!preedit_kana_.empty()) {
          // Always eat Space during preedit — even if candidates haven't arrived
          // yet — to prevent a literal space leaking into the application.
          *eaten = TRUE;
          if (cand_visible) {
            // Cycle the candidate using the existing snapshot.
            const HRESULT move_hr = candidate_ui_.MoveSelection(candidate_step);
            if (FAILED(move_hr)) return move_hr;
            selected_candidate_idx_ = candidate_ui_.GetSelected();
            const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
            if (FAILED(update_hr)) return update_hr;
          } else {
            // Snapshot the candidate list so commit always reflects what was
            // displayed, even if a late QueryCandidates response arrives later.
            const bool host_unavailable = IpcHostUnavailable();
            // Without cached candidates for this reading the window waits for its
            // own query (DEV-2628). So it does whenever Space flushed romaji, even
            // if the shown reading is the same: the cache was cleared above, and
            // all it can hold by now is the answer to the flush's per-key query.
            bool needs_window_query = !flushed.empty();
            {
              std::lock_guard<std::mutex> lk(candidates_mtx_);
              needs_window_query = needs_window_query || candidates_.empty();
            }
            if (!host_unavailable &&
                (needs_window_query || english_conversion || ambiguous_conversion ||
                 symbol_rewriter_.load(std::memory_order_relaxed) ||
                 emoji_rewriter_.load(std::memory_order_relaxed))) {
              {
                std::scoped_lock lk(candidates_mtx_, ipc_mtx_);
                if (candidate_window_show_pending_ && !ipc_pending_live_ &&
                    !ipc_pending_is_batch_ && ipc_pending_emoji_trigger_.empty() &&
                    ipc_pending_reading_ == CurrentPreeditSurface())
                  return S_OK;
                candidates_.clear();
                if (!ShowsClosedSelection()) shown_candidates_.clear();
                candidate_window_show_pending_ = false;
              }
              // Starts the wait with the query (DEV-2628).
              PostQueryCandidates(context, CurrentPreeditSurface(), false);
              return S_OK;
            }
            std::vector<TipCandidate> snapshot;
            auto closed_selection = KeptClosedSelection();
            {
              std::lock_guard<std::mutex> lk(candidates_mtx_);
              if (candidates_.empty() && host_unavailable) {
                // The pending query stays queued for when the Host returns;
                // until then the TIP-local candidates keep input moving.
                const std::string reading = CurrentPreeditSurface();
                candidates_ = BuildTipCandidates(reading, BuildLocalFallbackCandidates(reading),
                                                 number_rewriter_.load(std::memory_order_relaxed),
                                                 katakana_rewriter_.load(std::memory_order_relaxed),
                                                 /*symbol_rewriter_enabled=*/false,
                                                 DynamicCandidates(reading));
              }
              candidate_window_show_pending_ = false;
              snapshot = candidates_;
            }
            // The closed selection goes only once all that can throw is built.
            const auto items = BuildCandidateViews(snapshot);
            shown_candidates_ = std::move(snapshot);
            closed_selection_reading_.reset();
            if (!items.empty()) {
              selected_candidate_idx_ = 0;
              const RECT anchor = CompositionAnchorRect();
              const HRESULT begin_hr = candidate_ui_.BeginUI(thread_mgr_, anchor, items, 0);
              if (FAILED(begin_hr)) {
                RestoreClosedSelection(std::move(closed_selection));
                return begin_hr;
              }
              const HRESULT update_hr = RequestPreeditUpdate(context);
              if (update_hr == E_OUTOFMEMORY) {
                restore_preedit_state(rollback_state);
                return update_hr;
              }
              if (FAILED(update_hr) && closed_selection) {
                // The document keeps showing it, as in ShowCandidateWindowFromCache.
                candidate_ui_.EndUI();
                RestoreClosedSelection(std::move(closed_selection));
              }
            }
          }
        }
      }

    } else if ((IsActionKey(key_event, UserAction::Backward) ||
                IsActionKey(key_event, UserAction::Forward)) &&
               cand_visible && !shown_batch_segments_.empty()) {
      const auto rollback_state = capture_preedit_rollback_state();
      size_t target = batch_segment_cursor_;
      if (IsActionKey(key_event, UserAction::Backward) && target > 0) --target;
      if (IsActionKey(key_event, UserAction::Forward) && target + 1 < shown_batch_segments_.size())
        ++target;
      const auto hr = FocusBatchSegment(target);
      if (FAILED(hr)) {
        restore_preedit_state(rollback_state);
        return hr;
      }
      *eaten = TRUE;
      return request_preedit_update_or_restore_on_oom(rollback_state);
    } else if (IsActionKey(key_event, UserAction::Up) || IsActionKey(key_event, UserAction::Down)) {
      if (cand_visible) {
        const bool down = key_event->action == UserAction::Down;
        // PageUp / PageDown move a page; with one page they do nothing but are
        // still consumed (legacy-parity-spec §1.4).
        if (key_event->by_page &&
            core::CandidatePageCount(static_cast<size_t>(candidate_ui_.GetCount()),
                                     candidate_ui_.PageSplit()) <= 1) {
          *eaten = TRUE;
          return S_OK;
        }
        const auto rollback_state = capture_preedit_rollback_state();
        const HRESULT move_hr = key_event->by_page ? candidate_ui_.MovePage(down)
                                                   : candidate_ui_.MoveSelection(down ? +1 : -1);
        if (FAILED(move_hr)) return move_hr;
        selected_candidate_idx_ = candidate_ui_.GetSelected();
        const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
        if (FAILED(update_hr)) return update_hr;
        *eaten = TRUE;
      }

    } else if (IsActionKey(key_event, UserAction::Commit)) {
      const bool batch_waits =
          BatchRomajiEnabled() && batch_query_in_progress_ && !BatchHostUnavailable();
      if (cand_visible || (ShowsClosedSelection() && !batch_waits)) {
        const HRESULT commit_hr = CommitSelected(context);
        if (FAILED(commit_hr)) return commit_hr;
        *eaten = TRUE;
      } else if (batch_waits) {
        *eaten = TRUE;
      } else if (!preedit_kana_.empty() || romaji_.HasPending()) {
        // With the Host gone a waiting batch never answers, so Enter commits
        // the kana reading; CommitPreeditAsIs withdraws the pending request.
        const HRESULT commit_hr = CommitPreeditAsIs(context, /*observe_live=*/true, drawn_by_core);
        if (FAILED(commit_hr)) return commit_hr;
        *eaten = TRUE;
      }

    } else if (IsActionKey(key_event, UserAction::Cancel)) {
      if (cand_visible && BatchRomajiEnabled()) {
        // Batch conversion keeps its two-step Esc (the window first, then the
        // accumulated reading); every other window is cancelled in one press.
        const auto rollback_state = capture_preedit_rollback_state();
        candidate_ui_.EndUI();
        selected_candidate_idx_ = 0;
        live_display_reading_.clear();
        live_display_surface_.clear();
        live_display_segments_.clear();
        live_display_auto_punctuation_ = false;
        live_carries_.clear();
        const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
        if (FAILED(update_hr)) return update_hr;
        *eaten = TRUE;
      } else if (BatchRomajiEnabled() && batch_query_in_progress_) {
        CancelPendingQueriesForLifecycle();
        {
          std::lock_guard<std::mutex> lk(candidates_mtx_);
          candidates_.clear();
          candidate_window_show_pending_ = false;
        }
        batch_query_in_progress_ = false;
        *eaten = TRUE;
      } else if (cand_visible || !preedit_kana_.empty() || romaji_.HasPending()) {
        const auto rollback_state = capture_preedit_rollback_state();
        if (cand_visible) {
          candidate_ui_.EndUI();
          selected_candidate_idx_ = 0;
          shown_candidates_.clear();
        }
        preedit_kana_.clear();
        romaji_.Reset();
        ClearBatchState();
        {
          std::lock_guard<std::mutex> lk(candidates_mtx_);
          candidates_.clear();
          candidate_window_show_pending_ = false;
        }
        const HRESULT update_hr = request_preedit_update_or_restore_on_oom(rollback_state);
        if (FAILED(update_hr)) return update_hr;
        ResetTypoTracking();
        // First: a worker freed by the cancel would go on to an unsent prediction.
        ClearPrediction();
        CancelPendingQueriesForLifecycle();
        {
          // The answer may have come in during the update above (DEV-2684).
          std::lock_guard<std::mutex> lk(candidates_mtx_);
          candidates_.clear();
        }
        // A window opened from the live surface leaves live_display_* set even
        // after live conversion was switched off, so always clear it.
        live_display_reading_.clear();
        live_display_surface_.clear();
        live_display_segments_.clear();
        live_display_auto_punctuation_ = false;
        live_carries_.clear();
        *eaten = TRUE;
      }
    }
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::OnKeyDown", E_OUTOFMEMORY);
    core_action_in_progress_ = false;
    core_commit_selected_index_.reset();
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::OnKeyDown", E_FAIL);
    core_action_in_progress_ = false;
    core_commit_selected_index_.reset();
    return E_FAIL;
  }
  return S_OK;
}

STDMETHODIMP TextService::OnKeyUp(ITfContext* context, WPARAM wParam, LPARAM lParam, BOOL* eaten) {
  AZOOKEY_ASSERT_UI_THREAD();
  UNREFERENCED_PARAMETER(context);
  UNREFERENCED_PARAMETER(lParam);
  if (!eaten) return E_INVALIDARG;
  if (wParam == VK_SPACE) EndProofreadPress(/*released=*/true);
  *eaten = FALSE;
  return S_OK;
}

STDMETHODIMP TextService::OnPreservedKey(ITfContext* context, REFGUID rguid, BOOL* eaten) try {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!eaten) return E_INVALIDARG;
  *eaten = FALSE;
  if (final_punctuation_hold_) ResolveFinalPunctuationHold("preserved_key");
  // With the IME closed, in alphanumeric mode or in an app-disabled context,
  // F10 belongs to the application (menu activation). With a reading it goes on
  // to the key sinks, which commit the reading in half-width roman (spec §3.6).
  if (IsEqualGUID(rguid, kDebugWindowPreservedKeyGuid) &&
      IsActionKey(MapTipKey(VK_F10, 0, !preedit_kana_.empty() || romaji_.HasPending(),
                            candidate_ui_.IsShowing(), UnicodeInputActive()),
                  core::UserAction::ToggleDebugWindow) &&
      ClaimsDebugWindowKey(context)) {
    ToggleDebugWindow();
    *eaten = TRUE;
  }
  return S_OK;
} catch (...) {
  LogComBoundaryException("TextService::OnPreservedKey", E_FAIL);
  return E_FAIL;
}

STDMETHODIMP TextService::OnInitDocumentMgr(ITfDocumentMgr* pdim) {
  AZOOKEY_ASSERT_UI_THREAD();
  UNREFERENCED_PARAMETER(pdim);
  return S_OK;
}
STDMETHODIMP TextService::OnUninitDocumentMgr(ITfDocumentMgr* pdim) try {
  AZOOKEY_ASSERT_UI_THREAD();
  if (const void* identity = ComIdentity(pdim)) {
    std::erase(keyboard_open_seen_documents_, identity);
    if (focused_document_identity_ == identity) focused_document_identity_ = nullptr;
    if (keyboard_open_pending_document_ == identity) keyboard_open_pending_document_ = nullptr;
  }
  // DEV-1928: input taken back from a document that is going away has nowhere
  // to return; until it shows, it is dropped like other carried input.
  if (CarriedOriginBelongsToDocumentMgr(pdim)) ReleaseCarriedOrigin();
  if (ActiveContextBelongsToDocumentMgr(pdim)) {
    CleanupForLifecycleLoss(active_context_, /*release_active_context=*/true,
                            LifecycleCleanupFailurePolicy::ReleaseComposition);
  }
  if (CarriesUnshownInput() && SameComIdentity(pdim, carried_input_document_)) DropCarriedInput();
  if (proofread_context_ && pdim) {
    ITfDocumentMgr* document_mgr = nullptr;
    if (SUCCEEDED(proofread_context_->GetDocumentMgr(&document_mgr)) && document_mgr) {
      const bool owns_session = SameComIdentity(document_mgr, pdim);
      document_mgr->Release();
      if (owns_session) {
        ReleaseProofreadRange();
        EndProofreadSession("document_uninit");
      }
    }
  }
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnUninitDocumentMgr", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnUninitDocumentMgr", E_FAIL);
  return E_FAIL;
}
STDMETHODIMP TextService::OnSetFocus(ITfDocumentMgr* pdimFocus, ITfDocumentMgr* pdimPrevFocus) try {
  AZOOKEY_ASSERT_UI_THREAD();
  const bool document_changed = !SameComIdentity(pdimFocus, pdimPrevFocus);
  if (document_changed) {
    EndProofreadPress();
    NoteDoubleTapKeysUnseen();
  }
  if (state_log_ && document_changed) state_log_->secure = false;
  // M67 (app-profile-spec §13.4): the previous field ends before the initial
  // open of the new document can act on it. Its mode returns after the input
  // left there is committed; an IME that is off now restores nothing.
  std::optional<bool> restore_alnum;
  if (document_changed) {
    InvalidateCandidateExposure();
    if (keyboard_open_) restore_alnum = input_scope_field_.restore_alnum;
    input_scope_field_ = {};
  }
  ApplyInitialKeyboardOpenOnFocus(pdimFocus);
  UpdateInputModeLangBar();
  if (document_changed) {
    // DEV-1845: a termination after the switch is the focus loss's, not an edit.
    app_edit_key_passed_ = false;
    ResetTypoTracking();
    last_learned_commit_pairs_.clear();
    DropCommitUndoTarget("focus");
    pending_undo_correction_.reset();
    UnadviseTextEditSink();
    ReleaseProofreadRange();
    const bool log_key_path = KeyPathLogging();
    const bool had_active_context = active_context_ != nullptr;
    const bool had_composition = composition_ != nullptr;
    const uint64_t pending_before = KeyPathPendingLength(batch_raw_romaji_, preedit_kana_);
    // DEV-2353: why the pending input moved or stayed, for key_path_focus.
    std::string_view carry;
    // DEV-2353: a first key taken back from where it showed and not shown
    // since moves on to the document focused next, within its window.
    const bool carrying = CarriesUnshownInput();
    bool carry_on = false;
    if (carrying) {
      carry = CarriedInputMoveBlocker(pdimFocus);
      carry_on = carry.empty();
      if (carry_on) carry = "carried_on";
    }
    bool carry_input = carry_on || (!carrying && CanCarryUnshownInput(pdimFocus));
    if (carry_input && !carry_on) carry = "unshown";
    // Input typed in a field that is itself secure never leaves it.
    const bool drop_input =
        carry_input && !carry_on && active_context_ &&
        EvaluateInputGate(active_context_, client_id_, std::nullopt, true).secure;
    // DEV-1928: the first key's preedit shown just before the switch moves
    // too, once the old document has taken it back without committing it.
    // When it cannot, the composition commits there as before.
    ITfContext* shown_origin = nullptr;
    if (!carry_input && !carrying) carry = ShownFirstKeyCarryBlocker(pdimFocus);
    // DEV-2733: Excel focuses no document for a moment between the two. The
    // composition stays in the old document until the next one or the end of
    // the first key's window. A mode the left field gives back (§13.4) would
    // drop the input, so that switch commits as before.
    const bool hold =
        !pdimFocus && !carrying && !restore_alnum.value_or(false) && HoldShownFirstKey();
    if (hold) carry = "held";
    if (!carry_input && !carrying && carry.empty()) {
      if (EvaluateInputGate(active_context_, client_id_, std::nullopt, true).secure) {
        carry = "origin_secure";
      } else if (!FocusedDocumentKeepsCarriedInput(pdimFocus)) {
        carry = "focused_drops";
      } else if (!DiscardShownFirstKey(active_context_)) {
        carry = "discard_refused";
      } else {
        carry = "shown_first_key";
        carry_input = true;
        shown_origin = active_context_;
        shown_origin->AddRef();
      }
    }
    const auto first_key_deadline =
        hold ? std::nullopt : std::exchange(first_key_carry_deadline_, std::nullopt);
    const void* carried_from = ComIdentity(active_context_);
    carried_input_returned_ = false;
    if (!hold)
      CleanupForLifecycleLoss(active_context_, /*release_active_context=*/true,
                              LifecycleCleanupFailurePolicy::PreserveComposition, carry_input);
    const uint64_t epoch = lifecycle_epoch_;
    if (drop_input) {
      window_waiting_keys_.clear();
      ClearTextStateForLifecycle();
      carry_input = false;
      carry = "origin_secure";
    } else if (carry_on) {
      // The origin and its window stay; sessions queued in the origin and in
      // each document the input passed through must not show it there.
      pdimFocus->AddRef();
      if (carried_input_document_) carried_input_document_->Release();
      carried_input_document_ = pdimFocus;
      if (carried_from && std::find(carried_from_contexts_.begin(), carried_from_contexts_.end(),
                                    carried_from) == carried_from_contexts_.end())
        carried_from_contexts_.push_back(carried_from);
      ShowCarriedInput(pdimFocus);
    } else if (carry_input) {
      pdimFocus->AddRef();
      carried_input_document_ = pdimFocus;
      carried_from_contexts_.clear();
      if (carried_from) carried_from_contexts_.push_back(carried_from);
      ReleaseCarriedOrigin();
      carried_origin_context_ = std::exchange(shown_origin, nullptr);
      if (carried_origin_context_) carried_first_key_deadline_ = first_key_deadline;
      ShowCarriedInput(pdimFocus);
    }
    if (shown_origin) shown_origin->Release();
    if (log_key_path) {
      // DEV-2353: the tip log is shared by every process; these tell whose
      // switch this is and what kind of document took focus.
      std::string_view focus = "none";
      if (pdimFocus) {
        Microsoft::WRL::ComPtr<ITfContext> top;
        focus = SUCCEEDED(pdimFocus->GetTop(&top)) && top ? "context" : "no_context";
      }
      const auto process_id = static_cast<uint64_t>(GetCurrentProcessId());
      const auto thread_id = static_cast<uint64_t>(GetCurrentThreadId());
      try {
        if (secure_input_.load(std::memory_order_relaxed)) {
          // Neither why the input moved nor whether it went back: those tell
          // how many keys were pending.
          RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_focus",
                     {{"had_active_context", had_active_context},
                      {"secure", true},
                      {"carried", carry_input},
                      {"focus", SafeLogText(std::string(focus))},
                      {"process_id", process_id},
                      {"thread_id", thread_id}});
        } else {
          // DEV-1637: what the document switch did to input still pending.
          RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_focus",
                     {{"had_active_context", had_active_context},
                      {"composition_before", had_composition},
                      {"pending_before", pending_before},
                      {"composition_after", composition_ != nullptr},
                      {"pending_after", KeyPathPendingLength(batch_raw_romaji_, preedit_kana_)},
                      {"carried", carry_input},
                      {"focus", SafeLogText(std::string(focus))},
                      {"carry", SafeLogText(std::string(carry))},
                      {"returned", carried_input_returned_},
                      {"process_id", process_id},
                      {"thread_id", thread_id}});
        }
      } catch (...) {
      }
    }
    RestoreInputModeAfterInputScopeField(restore_alnum);
    if (pdimFocus) {
      Microsoft::WRL::ComPtr<ITfContext> top;
      if (SUCCEEDED(pdimFocus->GetTop(&top)) && top) AdviseTextEditSink(top.Get());
      // Without a context yet, the first key reads the field (§13.4).
      EnterInputScopeField(top.Get(), "focus");
      if (state_log_ && top) LogState(top.Get());
      // DEV-2886 (spec §4.3): the keys that waited for the window run after the
      // input they follow. Without a context the next key runs them. A focus
      // change inside a session above has already dealt with them.
      if (carry_input && top && !window_waiting_keys_.empty() && epoch == lifecycle_epoch_)
        (void)ReplayWindowWaitingKeys(top.Get());
    }
  }
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnSetFocus", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnSetFocus", E_FAIL);
  return E_FAIL;
}
STDMETHODIMP TextService::OnPushContext(ITfContext* pic) try {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
#ifdef AZOOKEY_TSF_TESTING
  if (testing::ConsumeComBoundaryAllocationFailureForTest()) throw std::bad_alloc();
#endif
  LogKeyPathContext("push", pic);
  InvalidateCandidateExposure();
  ClearReconversionState();
  last_learned_commit_pairs_.clear();
  // commit-undo-spec §4.2: a context push or pop drops the commit undo.
  DropCommitUndoTarget("context_push");
  pending_undo_correction_.reset();
  AdviseTextEditSink(pic);
  ClearCandidateStateForLifecycle(/*keep_selection=*/true);
  CancelPendingQueriesForLifecycle();
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnPushContext", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnPushContext", E_FAIL);
  return E_FAIL;
}
STDMETHODIMP TextService::OnPopContext(ITfContext* pic) try {
  StateAfter state_after{*this};
  AZOOKEY_ASSERT_UI_THREAD();
  LogKeyPathContext("pop", pic);
  InvalidateCandidateExposure();
  // commit-undo-spec §4.2, whichever context leaves.
  DropCommitUndoTarget("context_pop");
  pending_undo_correction_.reset();
  if (pic && SameComIdentity(pic, text_edit_context_)) {
    UnadviseTextEditSink();
    ITfDocumentMgr* document = nullptr;
    if (SUCCEEDED(pic->GetDocumentMgr(&document)) && document) {
      ITfContext* top = nullptr;
      if (SUCCEEDED(document->GetTop(&top)) && top) {
        if (!SameComIdentity(pic, top)) AdviseTextEditSink(top);
        top->Release();
      }
      document->Release();
    }
  }
  // The document may already be off its manager when OnUninitDocumentMgr runs.
  ReleaseProofreadRange();
  if (pic && proofread_context_ && SameComIdentity(pic, proofread_context_.Get()))
    EndProofreadSession("context_pop");
  // No lock comes from a context that is gone, and a mark kept for a retry
  // would leave every later select without one, and hold every bracket over a placed range back.
  for (auto* held : {&proofread_mark_, &proofread_mark_ending_})
    if (pic && *held && SameComIdentity(pic, (*held)->context())) held->reset();
  if (pic && proofread_selection_) {
    Microsoft::WRL::ComPtr<ITfContext> selected;
    if (FAILED(proofread_selection_->GetContext(&selected)) ||
        SameComIdentity(pic, selected.Get())) {
      proofread_selection_.Reset();
      proofread_mark_.reset();
      proofread_mark_ending_.reset();
    }
  }
  if (pic && SameComIdentity(pic, reconversion_cache_context_)) {
    ClearReconversionState();
    reconversion_cache_context_->Release();
    reconversion_cache_context_ = nullptr;
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    reconversion_cache_surface_.clear();
    reconversion_cache_candidates_.clear();
    reconversion_cache_reading_.clear();
  }
  if (pic && active_context_ && SameComIdentity(pic, active_context_)) {
    last_learned_commit_pairs_.clear();
    CleanupForLifecycleLoss(pic, /*release_active_context=*/true,
                            LifecycleCleanupFailurePolicy::PreserveComposition);
  }
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnPopContext", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnPopContext", E_FAIL);
  return E_FAIL;
}

STDMETHODIMP TextService::OnCompositionTerminated(TfEditCookie ecWrite,
                                                  ITfComposition* pComposition) try {
  AZOOKEY_ASSERT_UI_THREAD();
  // DEV-1845: the mark of the last edit key belongs to this termination only.
  const bool edit_key_passed = std::exchange(app_edit_key_passed_, false);
  if (composition_ != pComposition) return S_OK;
  Microsoft::WRL::ComPtr<ITfContext> state_context;
  if (state_log_) state_context = active_context_;
  StateAfter state_after{*this, state_context.Get(),
                         state_context ? std::optional<TfEditCookie>(ecWrite) : std::nullopt};
  // A late termination can release the previous document's last pending text.
  // Resolve focus on exit; LogState borrows ecWrite only for this same context.
  state_after.follow_focus = true;
  if (discarding_first_key_composition_) {
    // DEV-1928: the input leaves with the TIP for the focused document.
    composition_->Release();
    composition_ = nullptr;
    UnadviseCompositionMouseSink();
    return S_OK;
  }
  const bool external_termination = !etw_composition_end_in_progress_;
  if (external_termination) {
    ResetTypoTracking();
    // The keys waiting for the window or the held Enter go with the input (DEV-1813).
    window_waiting_keys_.clear();
    // A put-back input the app ended was not committed by the user (commit-undo-spec §7).
    pending_undo_correction_.reset();
  }
  std::string terminated_surface = external_termination
                                       ? (committing_ ? commit_surface_ : ShownSurfaceWithoutAKey())
                                       : std::string{};
  std::string previous_surface = std::move(composition_range_surface_);
  ITfRange* terminated_range = nullptr;
  if (!terminated_surface.empty()) {
    terminated_range = composition_range_;
    composition_range_ = nullptr;
    if (!terminated_range && FAILED(pComposition->GetRange(&terminated_range))) {
      if (terminated_range) terminated_range->Release();
      terminated_range = nullptr;
    }
  }
  // DEV-2065: the text the host keeps loses the preedit attribute now, as no
  // commit may follow (Esc drops the input without one). A failure leaves only
  // the attribute behind, never the composition (tsf-deep-integration-spec §5.6).
  if (terminated_range) {
    Microsoft::WRL::ComPtr<ITfContext> range_context;
    Microsoft::WRL::ComPtr<ITfProperty> property;
    if (SUCCEEDED(terminated_range->GetContext(range_context.GetAddressOf())) && range_context &&
        SUCCEEDED(range_context->GetProperty(GUID_PROP_ATTRIBUTE, property.GetAddressOf())) &&
        property && FAILED(ClearDisplayAttributes(ecWrite, property.Get(), terminated_range))) {
      try {
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
                   "commit_display_attribute_clear_failed");
      } catch (...) {
      }
    }
  }
  if (!etw_composition_end_in_progress_)
    core::EtwLogger::LogCompositionEnd(etw_composition_length_, false);
  composition_->Release();
  composition_ = nullptr;
  UnadviseCompositionMouseSink();
  ClearCandidateStateForLifecycle();
  CancelPendingQueriesForLifecycle();
  const bool preserve_pending_commit = committing_;
  // DEV-1845: a commit waiting for its session (DEV-1927) is the user's and
  // is finished as before, whatever key came last.
  const bool after_app_edit = external_termination && !preserve_pending_commit && edit_key_passed;
  const std::string pending_commit_surface = commit_surface_;
  const auto pending_commit_observation = pending_commit_observation_;
  ITfContext* pending_commit_context = commit_context_;
  if (pending_commit_context) pending_commit_context->AddRef();
  ClearTextStateForLifecycle();
  terminated_text_restored_ = false;
  if (!terminated_surface.empty() && terminated_range) {
    terminated_composition_surface_ = std::move(terminated_surface);
    terminated_composition_previous_surface_ = std::move(previous_surface);
    terminated_composition_range_ = terminated_range;
    terminated_composition_after_app_edit_ = after_app_edit;
  } else if (!terminated_surface.empty()) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "external_composition_range_unavailable");
  }
  if (preserve_pending_commit) {
    committing_ = true;
    commit_surface_ = pending_commit_surface;
    pending_commit_observation_ = pending_commit_observation;
    // The host ended the composition; the commit completes later, outside the
    // user's keystroke, so it does not open the undo window.
    if (pending_commit_observation_) pending_commit_observation_->arms_undo = false;
    SetCommitContext(pending_commit_context);
  }
  if (pending_commit_context) pending_commit_context->Release();
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnCompositionTerminated", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnCompositionTerminated", E_FAIL);
  return E_FAIL;
}

STDMETHODIMP TextService::EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo** ppEnum) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!ppEnum) return E_INVALIDARG;
  *ppEnum = nullptr;
  try {
    auto* enumerator = NewComBoundaryObject<azookey::tsf::EnumDisplayAttributeInfo>();
    if (!enumerator) return E_OUTOFMEMORY;
    *ppEnum = enumerator;
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::EnumDisplayAttributeInfo", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::EnumDisplayAttributeInfo", E_FAIL);
    return E_FAIL;
  }
}

STDMETHODIMP TextService::GetDisplayAttributeInfo(REFGUID guidInfo,
                                                  ITfDisplayAttributeInfo** ppInfo) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!ppInfo) return E_INVALIDARG;
  *ppInfo = nullptr;
  DisplayAttributeKind kind = DisplayAttributeKind::Input;
  if (FindDisplayAttributeKind(guidInfo, &kind)) {
    try {
      auto* info = NewComBoundaryObject<DisplayAttributeInfo>(kind);
      if (!info) return E_OUTOFMEMORY;
      *ppInfo = info;
      return S_OK;
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("TextService::GetDisplayAttributeInfo", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      LogComBoundaryException("TextService::GetDisplayAttributeInfo", E_FAIL);
      return E_FAIL;
    }
  }
  return E_INVALIDARG;
}

STDMETHODIMP TextService::OnMouseEvent(ULONG uEdge, ULONG uQuadrant, DWORD dwBtnStatus,
                                       BOOL* pfEaten) try {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!pfEaten) return E_INVALIDARG;
  *pfEaten = FALSE;
  if (!(dwBtnStatus & MK_LBUTTON)) return S_OK;
  if (!candidate_ui_.IsShowing() || !ShowsBatchSegments() ||
      attributed_segments_.size() != shown_batch_segments_.size())
    return S_OK;
  size_t index = 0;
  if (!SegmentIndexAtMouseEdge(attributed_segments_, uEdge, uQuadrant, &index)) return S_OK;
  *pfEaten = TRUE;
  if (index == batch_segment_cursor_) return S_OK;

  const size_t previous_cursor = batch_segment_cursor_;
  const auto previous_selections = batch_segment_selections_;
  const auto previous_candidates = shown_candidates_;
  const int previous_selected = selected_candidate_idx_;
  const HRESULT hr = FocusBatchSegment(index);
  if (FAILED(hr)) {
    batch_segment_cursor_ = previous_cursor;
    batch_segment_selections_ = previous_selections;
    shown_candidates_ = previous_candidates;
    selected_candidate_idx_ = previous_selected;
    const HRESULT restore_hr = candidate_ui_.BeginUI(thread_mgr_, CompositionAnchorRect(),
                                                     BuildCandidateViews(shown_candidates_),
                                                     selected_candidate_idx_, shown_batch_notice_);
    if (FAILED(restore_hr)) {
      // The window stays hidden; clear the batch state so the preedit matches it.
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "mouse_focus_restore_failed",
                 {{"hresult", static_cast<int64_t>(restore_hr)}});
      candidate_ui_.EndUI();
      ClearBatchState();
      ITfContext* context = mouse_tracker_context_ ? mouse_tracker_context_ : active_context_;
      if (context) RequestPreeditUpdate(context);
    }
    return hr;
  }
  ITfContext* context = mouse_tracker_context_ ? mouse_tracker_context_ : active_context_;
  if (!context) return S_OK;
  // A synchronous edit session must not unadvise the sink TSF is calling now.
  struct MouseEventScope {
    bool& flag;
    explicit MouseEventScope(bool& in_progress) : flag(in_progress) { flag = true; }
    ~MouseEventScope() { flag = false; }
    MouseEventScope(const MouseEventScope&) = delete;
    MouseEventScope& operator=(const MouseEventScope&) = delete;
  } scope(mouse_event_in_progress_);
  return RequestPreeditUpdate(context);
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnMouseEvent", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnMouseEvent", E_FAIL);
  return E_FAIL;
}

bool TextService::EnsureDisplayAttributeAtoms() {
  const auto all_registered = [this] {
    for (const TfGuidAtom atom : display_attribute_atoms_) {
      if (atom == TF_INVALID_GUIDATOM) return false;
    }
    return true;
  };
  if (all_registered()) return true;
  ITfCategoryMgr* category_mgr = nullptr;
  if (FAILED(CoCreateInstance(CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER,
                              IID_ITfCategoryMgr, reinterpret_cast<void**>(&category_mgr))) ||
      !category_mgr) {
    return false;
  }
  for (ULONG index = 0; index < kDisplayAttributeKindCount; ++index) {
    TfGuidAtom atom = TF_INVALID_GUIDATOM;
    if (SUCCEEDED(category_mgr->RegisterGUID(
            DisplayAttributeGuid(static_cast<DisplayAttributeKind>(index)), &atom))) {
      display_attribute_atoms_[index] = atom;
    }
  }
  category_mgr->Release();
  return all_registered();
}

void TextService::AdviseCompositionMouseSink(ITfContext* context, ITfRange* range) {
  // Re-advising keeps the composition, so keep the segments just painted.
  std::vector<DisplayedSegment> segments = std::move(attributed_segments_);
  UnadviseCompositionMouseSink();
  attributed_segments_ = std::move(segments);
  if (!context || !range) return;
  const auto log_failure = [](std::string_view event, HRESULT hr) noexcept {
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, event,
                 {{"hresult", static_cast<int64_t>(hr)}});
    } catch (...) {
      // Diagnostic logging is best-effort.
    }
  };
  ITfMouseTracker* tracker = nullptr;
  const HRESULT query_hr =
      context->QueryInterface(IID_ITfMouseTracker, reinterpret_cast<void**>(&tracker));
  if (FAILED(query_hr)) {
    log_failure("composition_mouse_tracker_query_failed", query_hr);
    return;
  }
  if (!tracker) return;
  DWORD cookie = 0;
  const HRESULT advise_hr =
      tracker->AdviseMouseSink(range, static_cast<ITfMouseSink*>(this), &cookie);
  if (FAILED(advise_hr)) {
    tracker->Release();
    log_failure("composition_mouse_sink_advise_failed", advise_hr);
    return;
  }
  mouse_tracker_ = tracker;
  mouse_sink_cookie_ = cookie;
  context->AddRef();
  mouse_tracker_context_ = context;
}

void TextService::UnadviseCompositionMouseSink() {
  attributed_segments_.clear();
  if (mouse_tracker_) {
    mouse_tracker_->UnadviseMouseSink(mouse_sink_cookie_);
    mouse_tracker_->Release();
    mouse_tracker_ = nullptr;
  }
  mouse_sink_cookie_ = 0;
  if (mouse_tracker_context_) {
    mouse_tracker_context_->Release();
    mouse_tracker_context_ = nullptr;
  }
}

STDMETHODIMP TextService::GetDisplayName(BSTR* name) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (name == nullptr) {
    return E_POINTER;
  }
  *name = SysAllocString(L"azooKey Settings");
  return *name != nullptr ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP TextService::Show(HWND parent, LANGID langid, REFGUID profile) try {
  AZOOKEY_ASSERT_UI_THREAD();
  const HRESULT hr = LaunchSettingsApplication(parent, langid, profile);
  RuntimeLog(FAILED(hr) ? azookey::logging::RuntimeLogLevel::Warn
                        : azookey::logging::RuntimeLogLevel::Info,
             FAILED(hr) ? "settings_launch_failed" : "settings_launch",
             {{"hr", static_cast<int64_t>(hr)}, {"langid", static_cast<uint64_t>(langid)}});
  return hr;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::Show", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::Show", E_FAIL);
  return E_FAIL;
}

HRESULT TextService::RequestPreeditUpdate(ITfContext* context, bool* request_accepted) {
  if (request_accepted) *request_accepted = false;
  if (!context) return E_INVALIDARG;
  // Every change of the reading outside core is drawn from here.
  if (closed_selection_reading_ && *closed_selection_reading_ != CurrentPreeditSurface())
    DropClosedSelection();
  // Outside core the answer outlives a change of the reading. Once anything else
  // is drawn it is an earlier answer, even when the reading comes back to it.
  if (!core_input_active_ && live_display_whole_observable_ &&
      CurrentDisplayedPreeditSurface() != live_display_surface_)
    live_display_whole_observable_ = false;
  const bool input_ended = CurrentDisplayedPreeditSurface().empty();
  ITfEditSession* edit = NewComBoundaryObject<EditSession>(this, context);
  if (!edit) return E_OUTOFMEMORY;
  std::erase(carried_from_contexts_, ComIdentity(context));
  if (active_context_ != context) {
    if (active_context_) active_context_->Release();
    active_context_ = context;
    active_context_->AddRef();
  }
  HRESULT hr_session = S_OK;
  HRESULT hr = context->RequestEditSession(client_id_, edit, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE,
                                           &hr_session);
  edit->Release();
  if (request_accepted) *request_accepted = SUCCEEDED(hr);
  if (KeyPathLogging() && !secure_input_.load(std::memory_order_relaxed)) {
    // DEV-1637: whether the preedit reached the document now or is queued.
    std::string_view mode = "request_failed";
    if (SUCCEEDED(hr)) {
      mode = hr_session == TF_S_ASYNC ? "async" : (SUCCEEDED(hr_session) ? "sync" : "failed");
    }
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "key_path_preedit",
                 {{"mode", SafeLogText(std::string(mode))},
                  {"hr", static_cast<int64_t>(SUCCEEDED(hr) ? hr_session : hr)},
                  {"composition", composition_ != nullptr}});
    } catch (...) {
    }
  }
  // For synchronous sessions TSF writes DoEditSession's result into hr_session
  // while returning S_OK from RequestEditSession itself. Return hr_session so
  // callers see real failures. An established asynchronous session reports
  // TF_S_ASYNC in hr_session; it is a success HRESULT and remains safe for
  // callers that use SUCCEEDED/FAILED rather than comparing with S_OK.
  const HRESULT result = SUCCEEDED(hr) ? hr_session : hr;
  // The text of an input that ended is not the next input's, even while an app
  // that queued the session still shows it. Callers undo the end on E_OUTOFMEMORY.
  if (input_ended && result != E_OUTOFMEMORY) composition_range_reading_.clear();
  return result;
}

void TextService::HoldRetryWaitingKey(ITfContext* context, WPARAM key, LPARAM key_data) {
  // Replayed after its release, a Ctrl+Shift+Space the TIP did not take would
  // be a press of its own and open the view (proofread-view-spec §2.1).
  if (IsProofreadKey(key, CurrentKeyModifiers())) return;
  // Only the reason, once per wait: never a key, its count or its timing.
  const auto log_drop = [this](const char* reason) noexcept {
    if (std::exchange(retry_waiting_drop_logged_, true)) return;
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "retry_waiting_key_dropped",
                 {{"reason", SafeLogText(reason)}});
    } catch (...) {
    }
  };
  // The window wait (DEV-1813) shares the 16.
  if (retry_waiting_keys_.size() + window_waiting_keys_.size() >= kMaxRetryWaitingKeys) {
    log_drop("full");
    return;
  }
  RetryWaitingKey waiting{ComIdentity(context), key, key_data, {}};
  // The key means what it meant when pressed (Shift, the OEM symbol).
  if (!TipGetKeyboardState(waiting.key_state.data())) {
    log_drop("key_state_unavailable");
    return;
  }
  retry_waiting_keys_.push_back(waiting);
}

// DEV-1813: the window query that Space sent is still unanswered, in core
// (InputState waits for its candidates) or on the TIP's Space path (English
// candidates and the rewriters), which keeps candidate_window_show_pending_.
// Batch conversion and the emoji search keep their own waits. The first
// segment's answer is waited for the same way, with the window kept open
// (segment-editing-spec §5.2).
bool TextService::AwaitingCandidateWindow() {
  if (AwaitingSegmentCandidates()) return true;
  if (committing_ || candidate_ui_.IsShowing()) return false;
  if (core_input_active_)
    return input_state_.awaiting_candidates() &&
           (input_state_.kind() == core::InputStateKind::Composing ||
            input_state_.kind() == core::InputStateKind::Previewing);
  // Without a Host this path offers the local candidates on the next Space.
  if (BatchRomajiEnabled() || emoji_mode_ != EmojiMode::Inactive || bracket_composition_ ||
      preedit_kana_.empty() || IpcHostUnavailable())
    return false;
  std::lock_guard<std::mutex> lock(candidates_mtx_);
  return candidate_window_show_pending_;
}

void TextService::HidePredictionForCandidateWindow() noexcept {
  try {
    if ((candidate_ui_.IsShowingPredictions() || !shown_predictions_.empty()) &&
        CandidateWindowDecided())
      ClearPrediction();
  } catch (...) {
    // Prediction is best-effort; a failed clear leaves the key's result alone.
  }
}

bool TextService::EatsTabWhileAwaitingCandidateWindow(ITfContext* context, WPARAM key,
                                                      uint32_t modifiers) {
  return key == VK_TAB &&
         (modifiers & (core::kModifierCtrl | core::kModifierAlt | core::kModifierWin)) == 0 &&
         SameComIdentity(context, active_context_) && AwaitingCandidateWindow();
}

std::vector<core::Candidate> TextService::DynamicCandidates(const std::string& reading) const {
  std::vector<core::Candidate> result;
  if (date_time_rewriter_.load(std::memory_order_relaxed)) {
    // §20.2: one clock read per candidate list, so every candidate in it
    // shares the same time.
    std::optional<core::LocalDateTime> now;
    {
      std::lock_guard<std::mutex> lock(local_time_for_test_mtx_);
      now = local_time_for_test_;
    }
    if (!now) {
      SYSTEMTIME local{};
      GetLocalTime(&local);
      now = core::LocalDateTime{local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute};
    }
    dynamic_candidate_clock_reads_.fetch_add(1, std::memory_order_relaxed);
    result = core::ExpandDateTimeCandidates(reading, *now);
  }
  // §20.6: the two kinds never share a reading, so at most one adds anything.
  if (calculator_rewriter_.load(std::memory_order_relaxed) &&
      number_rewriter_.load(std::memory_order_relaxed)) {
    auto calculated = core::ExpandCalculatorCandidates(reading);
    result.insert(result.end(), std::make_move_iterator(calculated.begin()),
                  std::make_move_iterator(calculated.end()));
  }
  return result;
}

// Without a Host the TIP-local candidates answer the window query that core
// waits for.
HRESULT TextService::OpenLocalCandidateWindow(ITfContext* context) {
  const std::string reading = input_state_.Reading();
  auto dynamic_candidates = DynamicCandidates(reading);
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    candidates_ = BuildTipCandidates(reading, BuildLocalFallbackCandidates(reading),
                                     number_rewriter_.load(std::memory_order_relaxed),
                                     katakana_rewriter_.load(std::memory_order_relaxed),
                                     /*symbol_rewriter_enabled=*/false, dynamic_candidates);
  }
  return ApplyInputStateResult(context,
                               input_state_.HandleCandidatesArrived(CoreCandidatesFromCache()));
}

bool TextService::AwaitingSegmentCandidates() const {
  return core_input_active_ && !committing_ &&
         input_state_.kind() == core::InputStateKind::Selecting &&
         input_state_.awaiting_segment_candidates();
}

// Segment-editing-spec §5.1, §5.2: what the TIP offers on its own for the first
// segment, as for the whole reading without a Host. Never empty: the reading
// itself is always the first one (BuildLocalFallbackCandidates).
std::vector<TipCandidate> TextService::LocalSegmentCandidates(const std::string& reading) const {
  return BuildTipCandidates(reading, BuildLocalFallbackCandidates(reading),
                            number_rewriter_.load(std::memory_order_relaxed),
                            katakana_rewriter_.load(std::memory_order_relaxed),
                            /*symbol_rewriter_enabled=*/false, DynamicCandidates(reading));
}

HRESULT TextService::OpenLocalSegmentCandidates(ITfContext* context) {
  return ApplySegmentCandidates(context,
                                LocalSegmentCandidates(input_state_.FirstSegmentReading()));
}

HRESULT TextService::ApplySegmentCandidates(ITfContext* context,
                                            std::vector<TipCandidate> candidates) {
  // The window takes the TIP metadata with the list core shows (ShowCandidateWindow).
  core_cached_metadata_ = std::move(candidates);
  std::vector<core::Candidate> list;
  list.reserve(core_cached_metadata_.size());
  for (const auto& item : core_cached_metadata_) {
    core::Candidate candidate;
    candidate.surface = item.field.surface;
    candidate.reading = item.field.reading;
    candidate.score = item.field.score;
    candidate.description = item.description;
    list.push_back(std::move(candidate));
  }
  const HRESULT hr =
      ApplyInputStateResult(context, input_state_.HandleSegmentCandidatesArrived(
                                         input_state_.FirstSegmentReading(), std::move(list)));
  // A result rolled back still waits for this query, whose answer stays cached.
  if (SUCCEEDED(hr)) segment_query_.reset();
  return hr;
}

// Segment-editing-spec §5.1: only the answer of the latest first segment's
// query counts. An answer that corrected the reading, and a candidate of
// another reading, are not used; the first segment's local candidates replace
// a list left with none of the Host's, so the wait always ends with candidates.
bool TextService::ApplySegmentCandidatesFromCache() {
  if (!AwaitingSegmentCandidates() || !segment_query_ || !active_context_) return false;
  std::vector<TipCandidate> answer;
  bool corrected = false;
  {
    std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
    if (candidates_query_token_ != segment_query_->token) return false;
    answer = candidates_;
    // Set with the candidates of this answer (the request id may have changed
    // since, when a new Host generation was sent the query again).
    corrected =
        corrected_reading_result_ && corrected_reading_result_->reading == segment_query_->reading;
    if (corrected) corrected_reading_result_.reset();
  }
  const std::string reading = segment_query_->reading;
  std::vector<TipCandidate> usable;
  if (!corrected) {
    for (auto& candidate : answer)
      if (candidate.local || candidate.field.reading == reading)
        usable.push_back(std::move(candidate));
  }
  if (std::none_of(usable.begin(), usable.end(),
                   [](const TipCandidate& candidate) { return !candidate.local; }))
    usable = LocalSegmentCandidates(reading);
  return SUCCEEDED(ApplySegmentCandidates(active_context_, std::move(usable)));
}

void TextService::CancelSegmentQuery() {
  if (!segment_query_) return;
  segment_query_.reset();
  CancelOutstandingQueries();
}

void TextService::CancelOutstandingQueries() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  bool need_notify = false;
  ipc_has_request_ = false;
  if (ipc_inflight_id_ != 0) {
    ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                               false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
    ipc_inflight_window_query_id_ = 0;
    need_notify = true;
  }
  // An answer already on its way fails the staleness check.
  ++ipc_pending_id_;
  TrimIpcSendQueueLocked();
  if (need_notify) ipc_cv_.notify_one();
}

// legacy-parity-spec §1.2: a key the window would take is held; Esc, the off
// keys and the switch to alphanumeric mode end the wait; any other key (←→,
// Home) goes on as if there were no wait. Tab is eaten before this (§3.4).
TextService::WindowWaitKey TextService::ClassifyWindowWaitKey(WPARAM key, LPARAM key_data,
                                                              uint32_t modifiers,
                                                              OpenCloseKeyAction open_close) {
  using core::UserAction;
  // An on key changes nothing while the IME is on; the off keys end the wait.
  if (open_close == OpenCloseKeyAction::Open) return WindowWaitKey::Pass;
  if (open_close != OpenCloseKeyAction::None) return WindowWaitKey::Drop;
  // A kana key types its kana, or chooses a candidate, whatever the layout
  // makes of it (input-style-spec §4.4). It is replayed over the window, where
  // it starts the next input (spec §2).
  if (LookupKanaKey(key, key_data, modifiers, KanaInputStyleForKey(/*next_input=*/true)))
    return WindowWaitKey::Hold;
  // Segment-editing-spec §5.2: the first segment's wait also holds ← → Ctrl+B
  // Ctrl+F, which a resized segment takes. A resize runs at once unless keys
  // wait before it; Space's wait holds it for the window (§4).
  const bool segment_wait = AwaitingSegmentCandidates();
  if (const auto selecting =
          MapTipKey(key, modifiers, /*has_preedit=*/true,
                    /*cand_visible=*/true, /*unicode_active=*/false, ResizesSegments())) {
    switch (selecting->action) {
      case UserAction::Cancel:
      case UserAction::ToggleHankaku:
      case UserAction::ToggleAlnum:
        return WindowWaitKey::Drop;
      case UserAction::Forward:
      case UserAction::Backward:
        return segment_wait ? WindowWaitKey::Hold : WindowWaitKey::Pass;
      case UserAction::ShrinkSegment:
      case UserAction::ExtendSegment:
        return segment_wait && window_waiting_keys_.empty() ? WindowWaitKey::Pass
                                                            : WindowWaitKey::Hold;
      case UserAction::ToggleDebugWindow:
      case UserAction::Forget:
        return WindowWaitKey::Pass;
      case UserAction::Input:
        // A symbol key whose character the reading does not take goes to the
        // app (spec §3.5 of tsf-deep-integration-spec); the window takes the rest.
        if ((key >= 'A' && key <= 'Z') || TypedDecimalDigit(key, key_data, modifiers))
          return WindowWaitKey::Hold;
        break;
      default:
        return WindowWaitKey::Hold;
    }
  }
  if (HasSystemModifier(modifiers)) return WindowWaitKey::Pass;
  // The characters the reading takes in (spec §3.5 of tsf-deep-integration-spec).
  if (TranslateOemCompositionSymbol(key, key_data) ||
      CurrentCustomRomajiCharacter(key, key_data, romaji_))
    return WindowWaitKey::Hold;
  if (TypedDecimalDigit(key, key_data, modifiers) && !BatchRomajiEnabled() &&
      number_rewriter_.load(std::memory_order_relaxed))
    return WindowWaitKey::Hold;
  return WindowWaitKey::Pass;
}

bool TextService::LeavesFinalPunctuationHold(ITfContext* context, WPARAM key) const {
  return final_punctuation_hold_ && !final_punctuation_hold_->replay && IsModifierOnlyKey(key) &&
         SameComIdentity(context, final_punctuation_hold_->context.get());
}

// DEV-1845 (legacy-parity-spec §1.4): the app's undo and redo, and the forget
// key that works only without input (§7.1), would act on the composition the
// TIP still holds. While input is shown they are eaten and do nothing. Unicode
// input (§6) and a commit waiting for its session keep their own handling.
bool TextService::ConsumesCompositionEditChord(ITfContext* context, WPARAM key,
                                               uint32_t modifiers) const {
  if ((modifiers & core::kModifierCtrl) == 0 ||
      (modifiers & (core::kModifierAlt | core::kModifierWin)) != 0)
    return false;
  const bool shift = (modifiers & core::kModifierShift) != 0;
  if (shift ? key != VK_BACK : (key != 'Z' && key != 'Y')) return false;
  if (committing_ || bracket_composition_ || external_edit_end_pending_ || UnicodeInputActive())
    return false;
  // The candidate list of a reconversion is a candidate selection too.
  if (reconversion_list_) return true;
  if (!SameComIdentity(context, active_context_)) return false;
  return composition_ != nullptr || !preedit_kana_.empty() || romaji_.HasPending() ||
         !batch_raw_romaji_.empty() || candidate_ui_.IsShowing();
}

// DEV-1845: the edit keys the TIP leaves to the app while a composition is
// shown. When the app ends the composition after one of them, an emptied range
// is the app's edit (tsf-deep-integration-spec §2.4) and is not written back.
void TextService::NoteKeyLeftToApp(ITfContext* context, WPARAM key, BOOL eaten) noexcept {
  if (eaten || !composition_ || committing_ || bracket_composition_ ||
      !SameComIdentity(context, active_context_))
    return;
  uint32_t modifiers = 0;
  try {
    modifiers = CurrentKeyModifiers();
  } catch (...) {
    return;
  }
  if ((modifiers & (core::kModifierAlt | core::kModifierWin)) != 0) return;
  const bool ctrl = (modifiers & core::kModifierCtrl) != 0;
  const bool shift = (modifiers & core::kModifierShift) != 0;
  bool edit = false;
  switch (key) {
    case VK_DELETE:
      // Delete alone usually does nothing at the end of the reading; Shift
      // cuts and Ctrl deletes a word.
      edit = ctrl || shift;
      break;
    case VK_INSERT:
      edit = shift && !ctrl;
      break;
    case 'X':
    case 'V':
    case 'Z':  // Ctrl+Shift+Z, the redo the TIP does not eat.
    case 'Y':
    case VK_BACK:
    case VK_RETURN:
      edit = ctrl;
      break;
    default:
      break;
  }
  if (edit) app_edit_key_passed_ = true;
}

// DEV-1845: the app changed the text of the live composition (Ctrl+Backspace,
// a paste or a cut over it). The TIP's input is no longer what the document
// shows, so it is dropped with the candidate and prediction windows, and the
// next edit session ends the composition, leaving the app's text as it is.
bool TextService::CheckLiveCompositionText(ITfContext* context, TfEditCookie cookie) {
  if (!composition_ || committing_ || bracket_composition_ || external_edit_end_pending_ ||
      !composition_range_readback_ || !SameComIdentity(context, active_context_))
    return false;
  // The text the document kept of the TIP's last write, which it may have cut
  // or normalized; a store whose anchor stays put (DEV-1806) keeps less.
  const std::wstring& expected = *composition_range_readback_;
  ITfRange* composition_range = nullptr;
  if (FAILED(composition_->GetRange(&composition_range)) || !composition_range) {
    if (composition_range) composition_range->Release();
    return false;
  }
  std::wstring text(expected.size() + 1, L' ');
  ULONG length = 0;
  const HRESULT read_hr =
      composition_range->GetText(cookie, 0, text.data(), static_cast<ULONG>(text.size()), &length);
  composition_range->Release();
  // Unread text counts as unchanged: only text read back proves an edit.
  if (FAILED(read_hr)) return false;
  text.resize(length);
  if (text == expected) return true;
  LogKeyPathExternalEdit("live_text_changed", text.empty(), "discarded");
  ResetTypoTracking();
  retry_waiting_keys_.clear();
  window_waiting_keys_.clear();
  ClearReconversionState();
  ClearCandidateStateForLifecycle();
  CancelPendingQueriesForLifecycle();
  ClearTextStateForLifecycle();
  external_edit_end_pending_ = true;
  // OnEndEdit holds the document's lock, so the session runs once it is free.
  ITfEditSession* edit = NewComBoundaryObject<EditSession>(this, context);
  if (!edit) return false;
  HRESULT session_hr = E_FAIL;
  (void)context->RequestEditSession(client_id_, edit, TF_ES_ASYNC | TF_ES_READWRITE, &session_hr);
  edit->Release();
  return false;
}

// DEV-1794 (dynamic-punctuation-spec §7.3): while Enter waits for the final
// request, a key that starts the next input from Idle waits with it and runs
// after the commit, so fast typing never cuts the final answer short. Other
// keys (Esc, the off keys, Enter, Space, Backspace, navigation) end the wait
// at once with the surface shown, since after the commit they belong to the
// app and a held key could not be handed back to it.
bool TextService::HoldsKeyForFinalPunctuation(ITfContext* context, WPARAM key, LPARAM key_data) {
  if (!final_punctuation_hold_ || final_punctuation_hold_->replay ||
      !SameComIdentity(context, final_punctuation_hold_->context.get()))
    return false;
  const uint32_t modifiers = CurrentKeyModifiers();
  if (HasSystemModifier(modifiers) ||
      ClassifyOpenCloseKey(static_cast<uint32_t>(key), modifiers,
                           local_settings_.ConvertKeysActionSnapshot()) != OpenCloseKeyAction::None)
    return false;
  // A kana key starts the next input whatever its VK (input-style-spec §4.4).
  if (LookupKanaKey(key, key_data, modifiers, local_settings_.InputStyleSnapshot())) return true;
  const auto idle = MapTipKey(key, modifiers, /*has_preedit=*/false, /*cand_visible=*/false,
                              /*unicode_active=*/false);
  if (idle && idle->action == core::UserAction::Input &&
      ((key >= 'A' && key <= 'Z') || TranslateOemCompositionSymbol(key, key_data)))
    return true;
  // A character of the custom romaji table starts the next input as well.
  core::RomajiKanaConverter idle_romaji;
  idle_romaji.SetCustomTable(local_settings_.RomajiSnapshot());
  return CurrentCustomRomajiCharacter(key, key_data, idle_romaji).has_value();
}

void TextService::HoldWindowWaitingKey(ITfContext* context, WPARAM key, LPARAM key_data,
                                       bool tracked) {
  const auto log_drop = [this](const char* reason) noexcept {
    if (std::exchange(retry_waiting_drop_logged_, true)) return;
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "window_waiting_key_dropped",
                 {{"reason", SafeLogText(reason)}});
    } catch (...) {
    }
  };
  if (window_waiting_keys_.empty()) retry_waiting_drop_logged_ = false;
  if (retry_waiting_keys_.size() + window_waiting_keys_.size() >= kMaxRetryWaitingKeys) {
    log_drop("full");
    return;
  }
  RetryWaitingKey waiting{ComIdentity(context), key, key_data, {}, tracked};
  if (!TipGetKeyboardState(waiting.key_state.data())) {
    log_drop("key_state_unavailable");
    return;
  }
  window_waiting_keys_.push_back(waiting);
}

// DEV-1813: the keys held while the window waited run in order, as typed,
// each with the key state of its press, now that the window is open (or the
// wait ended without one). A key that waits again (a replayed Space after a
// replayed Backspace) is held again by OnKeyDown itself. A key's edit session
// may move the focus: the cleanup then takes the keys left out of
// replaying_window_keys_, which ends every replay under way (DEV-2886).
HRESULT TextService::ReplayWindowWaitingKeys(ITfContext* context) {
  const Microsoft::WRL::ComPtr<ITfContext> kept_context(context);
  // A replay inside a replayed key runs before the keys the outer one has left.
  const ReplayingKeys replaying{replaying_window_keys_};
  replaying.keys.insert(replaying.keys.begin(), window_waiting_keys_.begin(),
                        window_waiting_keys_.end());
  window_waiting_keys_.clear();
  std::array<BYTE, 256> current_state{};
  if (!TipGetKeyboardState(current_state.data())) {
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "window_waiting_key_dropped",
                 {{"reason", SafeLogText("key_state_unavailable")}});
    } catch (...) {
    }
    return S_OK;
  }
  while (replaying.keys.size() > replaying.outer) {
    RetryWaitingKey waiting = replaying.keys.front();
    replaying.keys.erase(replaying.keys.begin());
    if (waiting.context && waiting.context != ComIdentity(context)) continue;
    BOOL replay_eaten = FALSE;
    HRESULT hr = S_OK;
    (void)TipSetKeyboardState(waiting.key_state.data());
    try {
      // A window key was tracked for typo and undo when it was pressed; a key
      // held with Enter is tracked now, after the commit it waited for.
      if (waiting.tracked) {
        typo_test_key_context_ = context;
        typo_test_key_ = waiting.key;
      }
      // Typed before the key that is down now, so it does not end that press.
      // Anything else that ended it meanwhile does.
      const auto proofread_press = proofread_press_;
      const uint64_t proofread_press_ends = proofread_press_ends_;
      replaying_key_ = true;
      hr = OnKeyDown(context, waiting.key, waiting.key_data, &replay_eaten);
      if (proofread_press_ends_ == proofread_press_ends) proofread_press_ = proofread_press;
    } catch (...) {
      (void)TipSetKeyboardState(current_state.data());
      throw;
    }
    (void)TipSetKeyboardState(current_state.data());
    if (hr == E_OUTOFMEMORY) return hr;
  }
  return S_OK;
}

void TextService::ReplayWindowWaitingKeysIfReady() {
  // The keys held with Enter run when its commit resolves, not on a notification,
  // and carried keys (DEV-2886) once their document has a context.
  if (window_waiting_keys_.empty() || !active_context_ || final_punctuation_hold_ ||
      AwaitingCandidateWindow())
    return;
  (void)ReplayWindowWaitingKeys(active_context_);
}

// DEV-1750: once a key retries a refused commit, the keys that waited for it
// and then that key are handled in order, as typed. Each waiting key runs
// with its own key state, which every key-state reader (GetKeyState, the OEM
// and digit translation) sees, and is put back right after. A key the TIP
// does not take then is dropped: the host already gave it to the TIP.
HRESULT TextService::ReplayRetryWaitingKeys(ITfContext* context, WPARAM retry_key,
                                            LPARAM retry_key_data,
                                            const ProofreadPressKey& proofread_key) {
  auto keys = std::move(retry_waiting_keys_);
  retry_waiting_keys_.clear();
  std::array<BYTE, 256> current_state{};
  const bool restore_state = TipGetKeyboardState(current_state.data()) != FALSE;
  for (auto& waiting : keys) {
    if (!restore_state) break;
    // A key typed in another context is not shown there either; drop it.
    if (waiting.context != ComIdentity(context)) continue;
    BOOL replay_eaten = FALSE;
    HRESULT hr = S_OK;
    (void)TipSetKeyboardState(waiting.key_state.data());
    // A replayed key may commit and so replay the keys that wait again.
    const bool outer_replay = std::exchange(replaying_waiting_key_, true);
    try {
      // The key was tracked for typo and undo when it was pressed.
      typo_test_key_context_ = context;
      typo_test_key_ = waiting.key;
      // Typed before the key that is down now, so it does not end that press.
      const auto proofread_press = proofread_press_;
      const uint64_t proofread_press_ends = proofread_press_ends_;
      replaying_key_ = true;
      hr = OnKeyDown(context, waiting.key, waiting.key_data, &replay_eaten);
      replaying_waiting_key_ = outer_replay;
      if (proofread_press_ends_ == proofread_press_ends) proofread_press_ = proofread_press;
    } catch (...) {
      replaying_waiting_key_ = outer_replay;
      (void)TipSetKeyboardState(current_state.data());
      throw;
    }
    (void)TipSetKeyboardState(current_state.data());
    if (hr == E_OUTOFMEMORY) return hr;
  }
  BOOL retry_eaten = FALSE;
  typo_test_key_context_ = context;
  typo_test_key_ = retry_key;
  // A press that ended meanwhile, in a commit or a waiting key, still answers
  // for this key, which came before that, but not for what comes after.
  const auto proofread_press = std::exchange(proofread_press_, proofread_key.answer);
  const uint64_t proofread_press_ends = proofread_press_ends_;
  replaying_key_ = true;
  const HRESULT hr = OnKeyDown(context, retry_key, retry_key_data, &retry_eaten);
  if (proofread_press_ends != proofread_key.ends && proofread_press_ends_ == proofread_press_ends)
    proofread_press_ = proofread_press;
  return hr == E_OUTOFMEMORY ? hr : S_OK;
}

HRESULT TextService::RequestCommitEditSession(ITfContext* context) {
  if (!context) return E_INVALIDARG;
  // A delayed grant in a different scope cannot make a secure commit eligible.
  if (immersive_mode_ || secure_input_.load(std::memory_order_relaxed)) commit_readings_.clear();
  std::erase(carried_from_contexts_, ComIdentity(context));
  if (active_context_ != context) {
    if (active_context_) active_context_->Release();
    active_context_ = context;
    active_context_->AddRef();
  }

  ITfEditSession* edit = NewComBoundaryObject<EditSession>(this, context);
  if (!edit) return E_OUTOFMEMORY;
  HRESULT hr_session = E_FAIL;
  const HRESULT hr =
      context->RequestEditSession(client_id_, edit, TF_ES_SYNC | TF_ES_READWRITE, &hr_session);
  edit->Release();
  // RequestEditSession can report S_OK even when a sync session was not run.
  // DoEditSession clears this state only after the commit path really finishes.
  const bool commit_completed =
      SUCCEEDED(hr) && SUCCEEDED(hr_session) && !committing_ && commit_surface_.empty();
  LogKeyPathCommitSession(hr, hr_session, commit_completed);
  // tsf-deep-integration-spec §2.4.1: Word grants no sync lock outside its own
  // key callback (a click) or for F10, and runs an async session later. The
  // commit also waits for the next key, whichever comes first.
  if (SUCCEEDED(hr) && hr_session == TF_E_SYNCHRONOUS && committing_) {
    if (ITfEditSession* deferred = NewComBoundaryObject<EditSession>(this, context, true)) {
      HRESULT hr_deferred = E_FAIL;
      const HRESULT hr_request = context->RequestEditSession(
          client_id_, deferred, TF_ES_ASYNC | TF_ES_READWRITE, &hr_deferred);
      deferred->Release();
      LogKeyPathCommitSession(hr_request, hr_deferred, /*completed=*/false);
    } else {
      // No async session is asked for; the commit waits for the next key alone.
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
                 "commit_deferred_session_allocation_failed");
    }
  }
  if (FAILED(hr)) return hr;
  if (FAILED(hr_session)) return hr_session;
  if (commit_completed) ClearCommitContext();
  return commit_completed ? S_OK : E_FAIL;
}

HRESULT TextService::FinishDeferredCommit(ITfContext* context) {
  // The deferred session handles a requested Off without replaying any of the
  // waiting keys. The commit records no recent commit or undo target
  // (commit-undo-spec §4.1).
  retry_waiting_keys_.clear();
  retry_waiting_drop_logged_ = false;
  ClearCommitContext();
  // Spec §4.3 (DEV-2356): text this session wrote back is in place before the
  // next key, so that key's focus cleanup writes nothing and the key is typed.
  terminated_text_restored_ = false;
  // Segment-editing-spec §6.2: the remaining reading asks for its list now.
  if (completed_partial_commit_) return FinishPartialCommit(context);
  preedit_kana_.clear();
  romaji_.Reset();
  live_display_reading_.clear();
  live_display_surface_.clear();
  live_display_segments_.clear();
  live_display_auto_punctuation_ = false;
  live_carries_.clear();
  input_state_ = input_state_.Reset();
  core_marked_surface_.clear();
  ClearBatchState();
  return S_OK;
}

bool TextService::ShowsClosedSelection() const {
  return closed_selection_reading_ && !core_input_active_;
}

void TextService::DropClosedSelection() {
  if (!closed_selection_reading_) return;
  closed_selection_reading_.reset();
  selected_candidate_idx_ = 0;
  shown_candidates_.clear();
}

std::optional<TextService::ClosedSelection> TextService::KeptClosedSelection() const {
  if (!ShowsClosedSelection()) return std::nullopt;
  return ClosedSelection{*closed_selection_reading_, closed_selection_learning_allowed_,
                         selected_candidate_idx_,    shown_candidates_,
                         shown_batch_segments_,      batch_segment_selections_,
                         batch_segment_cursor_};
}

void TextService::RestoreClosedSelection(std::optional<ClosedSelection> kept) {
  // The input may have ended while the app refused the draw.
  if (!kept || kept->reading != CurrentPreeditSurface()) return;
  closed_selection_reading_ = std::move(kept->reading);
  closed_selection_learning_allowed_ = kept->learning_allowed;
  selected_candidate_idx_ = kept->selected;
  shown_candidates_ = std::move(kept->shown);
  shown_batch_segments_ = std::move(kept->batch_segments);
  batch_segment_selections_ = std::move(kept->segment_selections);
  batch_segment_cursor_ = kept->segment_cursor;
  // A correction in the refused window's answer is of its list.
  std::lock_guard<std::mutex> lock(candidates_mtx_);
  corrected_reading_result_.reset();
}

void TextService::ClearCandidateStateForLifecycle(bool keep_selection) {
  ClearPrediction();
  prediction_cache_.clear();
  prediction_last_query_key_.clear();
  // DEV-2981: the composition may go on without its window.
  if (keep_selection && candidate_ui_.IsShowing() && selected_candidate_idx_ >= 0 &&
      static_cast<size_t>(selected_candidate_idx_) < shown_candidates_.size()) {
    closed_selection_reading_ = CurrentPreeditSurface();
    closed_selection_learning_allowed_ = batch_learning_allowed_;
  }
  candidate_ui_.EndUI();
  if (!keep_selection || !closed_selection_reading_) {
    closed_selection_reading_.reset();
    selected_candidate_idx_ = 0;
    shown_candidates_.clear();
  }
  caret_pt_ = {0, 0};
  caret_pt_valid_ = false;
  caret_rect_valid_ = false;
  {
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidates_.clear();
    candidate_window_show_pending_ = false;
    corrected_reading_result_.reset();
  }
}

void TextService::CancelPendingQueriesForLifecycle() {
  // Focus loss, composition end and deactivation leave no held commit and no timer.
  AbortFinalPunctuationHold();
  punctuation_timer_.CancelAll();
  prediction_left_context_.clear();
  // Input that goes on has no answer to wait for: Enter and Space act again.
  batch_query_in_progress_ = false;
  std::lock_guard<std::mutex> lk(ipc_mtx_);
  const bool can_send_cancel = ipc_thread_.joinable() && !ipc_stop_.load();
  bool need_notify = false;
  ipc_has_request_ = false;
  if (can_send_cancel && ipc_inflight_id_ != 0) {
    ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                               false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
    ipc_inflight_window_query_id_ = 0;
    need_notify = true;
  }
  ipc_pending_batch_notice_.clear();
  ++ipc_pending_id_;
  ipc_pending_left_context_.clear();
  TrimIpcSendQueueLocked();
  if (need_notify) ipc_cv_.notify_one();
}

void TextService::SetCommitContext(ITfContext* context) {
  // Every commit path comes here: the next composition asks for predictions
  // with the context its own query captures, never this one's (DEV-1818).
  prediction_left_context_.clear();
  DropClosedSelection();
  if (commit_context_ == context) return;
  ClearCommitContext();
  commit_context_ = context;
  if (commit_context_) commit_context_->AddRef();
}

void TextService::ClearCommitContext() {
  if (commit_context_) {
    commit_context_->Release();
    commit_context_ = nullptr;
  }
}

void TextService::InvalidateCandidateExposure() {
  exposure_generation_.fetch_add(1, std::memory_order_relaxed);
  candidate_ui_.InvalidateNativeCandidateExposure();
  reconversion_exposure_target_.reset();
  last_commit_exposure_id_.reset();
  if (undo_target_) undo_target_->exposure_observation_id.reset();
  if (commit_undo_target_) commit_undo_target_->exposure_observation_id.reset();
  if (pending_undo_correction_) pending_undo_correction_->exposure_observation_id.reset();
}

std::optional<TextService::CommitExposure> TextService::CaptureCommitExposure(
    size_t chosen_index) const noexcept {
  const auto drawn = candidate_ui_.GetNativeCandidateExposure();
  if (!drawn || drawn->first_row < 0 || drawn->row_count <= 0 || thread_focus_lost_ ||
      !shown_batch_segments_.empty() || chosen_index >= shown_candidates_.size())
    return std::nullopt;
  const auto begin = static_cast<size_t>(drawn->first_row);
  const auto count = static_cast<size_t>(drawn->row_count);
  if (begin > shown_candidates_.size() || count > shown_candidates_.size() - begin ||
      chosen_index < begin || chosen_index >= begin + count)
    return std::nullopt;

  const auto& chosen = shown_candidates_[chosen_index];
  const auto& origin = chosen.exposure_origin;
  if (!origin || origin->generation != exposure_generation_.load(std::memory_order_relaxed) ||
      chosen.field.tag == kEnglishCandidateTag || UsableCandidateSegments(chosen.field))
    return std::nullopt;

  try {
    CommitExposure exposure{origin, drawn->shown_at_ms, {}};
    exposure.positions.reserve(count);
    for (size_t i = begin; i < begin + count; ++i) {
      const auto& row = shown_candidates_[i];
      if (row.exposure_origin == origin && row.field.tag != kEnglishCandidateTag)
        exposure.positions.push_back(row.response_index);
    }
    return exposure;
  } catch (const std::bad_alloc&) {
    return std::nullopt;
  }
}

void TextService::PostPendingCommitObservation(ITfContext* context,
                                               std::optional<TfEditCookie> edit_cookie,
                                               ITfRange* committed_range) {
  if (!pending_commit_observation_) return;
  auto pending = std::move(*pending_commit_observation_);
  pending_commit_observation_.reset();
  // M60 §6.4: an English candidate is learned under the raw romaji, which the
  // Host returned as its reading, not the kana the composition showed. That
  // keeps it out of kana learning, for a single commit and for one segment.
  if (ipc_host_english_candidates_.load(std::memory_order_relaxed)) {
    const auto use_raw_romaji = [](PendingCommitObservation& observation) {
      if (observation.chosen.tag == static_cast<uint8_t>(core::CandidateTag::English) &&
          IsRawRomajiReading(observation.chosen.reading))
        observation.reading = observation.chosen.reading;
    };
    use_raw_romaji(pending);
    for (auto& segment : pending.segments) use_raw_romaji(segment);
  }
  // Spec §7.2: a commit that was not observed is not the "last commit", so
  // Ctrl+Shift+Backspace must not reach an older pair past it.
  last_learned_commit_pairs_.clear();
  undo_target_.reset();
  last_commit_undo_pair_.reset();
  last_commit_exposure_id_.reset();
  reconversion_exposure_target_.reset();
  if (!pending.learning_allowed) return;
  // PostIpcSend drops observations while the context is secure.
  const bool sendable = !pending.secure && !secure_input_.load(std::memory_order_relaxed);
  // The TIP addresses the kana channel by pair only; English-tagged commits
  // go to the English store, which the pair form cannot name.
  auto record = [this, sendable](const PendingCommitObservation& observation) {
    if (!sendable || observation.chosen.tag == static_cast<uint8_t>(core::CandidateTag::English))
      return;
    last_learned_commit_pairs_.emplace_back(observation.reading, observation.chosen.surface);
  };
  try {
    std::optional<std::string> exposure_observation_id;
#ifdef AZOOKEY_TSF_TESTING
    if (testing::ConsumePendingCommitObservationFailureForTest()) {
      throw std::bad_alloc();
    }
#endif
    if (pending.segments.empty()) {
      auto exposure = std::move(pending.exposure);
      if (exposure) {
        try {
          if (!context || !sendable ||
              exposure->origin->generation !=
                  exposure_generation_.load(std::memory_order_relaxed)) {
            exposure.reset();
          } else {
            const auto privacy = EvaluatePrivacy(context, false, edit_cookie);
            if (privacy.secure || !privacy.learning_allowed) {
              InvalidateCandidateExposure();
              exposure.reset();
            }
          }
        } catch (...) {
          exposure.reset();
        }
      }
      exposure_observation_id =
          PostCommitObservation(pending.reading, pending.chosen, pending.shown, pending.secure,
                                pending.learning_allowed, std::move(exposure));
      record(pending);
    } else if (ipc_host_commit_segments_.load(std::memory_order_relaxed)) {
      ipc::CommitSegmentsObservationRequest request;
      request.observation_id = NextCommitObservationId();
      request.secure = pending.secure;
      request.learning_allowed = pending.learning_allowed;
      request.app = AppToSend(request.secure, request.learning_allowed);
      for (const auto& segment : pending.segments)
        request.segments.push_back(
            {segment.reading, segment.chosen, segment.shown, segment.is_auto_punctuation});
      auto payload = ipc::BuildCommitSegmentsObservationRequest(request);
      if (payload.size() < ipc::kMaxFrameSize - 1024) {
        PostIpcSend(ipc::MessageType::CommitSegmentsObservation, std::move(payload), true);
        for (const auto& segment : pending.segments)
          if (!segment.is_auto_punctuation) record(segment);
      }
    } else {
      for (const auto& segment : pending.segments) {
        // Section 7.4 fallback: an automatic mark has no reading and is never learned.
        if (segment.is_auto_punctuation) continue;
        PostCommitObservation(segment.reading, segment.chosen, segment.shown, pending.secure,
                              pending.learning_allowed);
        record(segment);
      }
    }
    // A Backspace right after this commit erases its last segment, so that
    // segment is the undo target, and only when it was learned: an English or
    // unsent last segment arms nothing rather than an earlier segment.
    // The window opens only in the context the text edit sink watches: a
    // caret move there closes it in OnEndEdit, and elsewhere it could not.
    const auto& last = pending.segments.empty() ? pending : pending.segments.back();
    const void* committed_context =
        ComIdentity(commit_context_ ? commit_context_ : active_context_);
    if (pending.arms_undo && committed_context &&
        committed_context == ComIdentity(text_edit_context_) &&
        !last_learned_commit_pairs_.empty() &&
        last.chosen.tag != static_cast<uint8_t>(core::CandidateTag::English) &&
        last_learned_commit_pairs_.back() == std::pair{last.reading, last.chosen.surface}) {
      undo_target_ = UndoTarget{last.reading, last.chosen.surface, committed_context,
                                std::chrono::steady_clock::now()};
      undo_target_->exposure_observation_id = exposure_observation_id;
    }
    // commit-undo-spec §7: an undo of this commit names its last learned pair,
    // the automatic punctuation left out; an English or unsent last pair names
    // none, and neither do the sections of a mixed-English commit.
    const PendingCommitObservation* named = pending.segments.empty() ? &pending : nullptr;
    for (auto segment = pending.segments.rbegin(); segment != pending.segments.rend(); ++segment) {
      if (segment->is_auto_punctuation) continue;
      named = &*segment;
      break;
    }
    if (named && !pending.per_section_mixed_english && !last_learned_commit_pairs_.empty() &&
        named->chosen.tag != static_cast<uint8_t>(core::CandidateTag::English) &&
        last_learned_commit_pairs_.back() == std::pair{named->reading, named->chosen.surface}) {
      last_commit_undo_pair_ = last_learned_commit_pairs_.back();
      last_commit_exposure_id_ = exposure_observation_id;
    }
    // Only a watched context can tell us that an editor changed the committed span.
    if (exposure_observation_id && committed_range && SameComIdentity(context, text_edit_context_))
      reconversion_exposure_target_ = ReconversionExposureTarget{
          committed_range, std::move(*exposure_observation_id), pending.chosen.surface};
  } catch (...) {
    // The document commit has already succeeded by the time pending commit
    // observations are posted. Drop best-effort learning telemetry rather than
    // reporting commit failure and making the same text retryable.
  }
}

void TextService::ResetTypoTracking() {
  // Focus, activation and lifecycle loss end the undo window with the typo one:
  // the first key after returning is no immediate reaction to the commit.
  undo_target_.reset();
  typo_tracker_.Reset();
  pending_typo_commit_.reset();
  typo_test_key_context_ = nullptr;
  typo_observation_generation_.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  std::erase_if(ipc_send_queue_,
                [](const auto& item) { return item.type == ipc::MessageType::ObserveTypo; });
}

bool TextService::CanSendQueuedItem(const IpcSendItem& item) const {
  // A correction queued before a reconnect must not reach a Host that no
  // longer advertises commit_correction; the gate at posting time is not enough.
  if (item.type == ipc::MessageType::CommitCorrection)
    return ipc_host_commit_correction_.load(std::memory_order_relaxed);
  return item.type != ipc::MessageType::ObserveTypo ||
         (!secure_input_.load(std::memory_order_relaxed) &&
          typo_learning_allowed_.load(std::memory_order_relaxed) &&
          item.typo_generation == typo_observation_generation_.load(std::memory_order_relaxed));
}

void TextService::TrackTypoKey(ITfContext* context, WPARAM key) {
#ifdef AZOOKEY_TSF_TESTING
  ++typo_tracked_keys_;
#endif
  if (committing_) return;  // A retry key is consumed before the next input.
  if ((active_context_ && !SameComIdentity(context, active_context_)) || !keyboard_open_ ||
      alnum_mode_ || IsContextKeyboardDisabled(context)) {
    ResetTypoTracking();
    return;
  }
  const bool empty = CurrentPreeditSurface().empty();
  const bool backspace = key == VK_BACK && !HasSystemModifier(CurrentKeyModifiers());
  if (backspace && empty && typo_tracker_.CanArmPostCommitBackspace() &&
      !ResolvePrivacy(context, false).learning_allowed)
    return;
  typo_tracker_.BeginKey(backspace, empty);
}

// User-learning-enhancement-spec §4.1: only the first key after a learned
// commit can take it back, mirroring the typo tracker's post-commit window. A
// plain Backspace there sends "undo". Ctrl+Shift+Backspace is the Forget key
// and only forgets; a system modifier closes the window without an undo.
void TextService::TrackUndoKey(ITfContext* context, WPARAM key) {
  if (committing_ || !undo_target_) return;  // A retry key is consumed before the next input.
  auto target = std::move(*undo_target_);
  undo_target_.reset();
  // The Backspace must land in the context that was committed to: a focus
  // change can leave the record while active_context_ is already released.
  // The window is also short: a Backspace long after the commit is more
  // likely an ordinary edit than a reaction to the committed word.
  constexpr auto kUndoWindow = std::chrono::seconds(5);
  if (key != VK_BACK || HasSystemModifier(CurrentKeyModifiers()) ||
      !CurrentPreeditSurface().empty() || candidate_ui_.IsShowing() ||
      last_learned_commit_pairs_.empty() || !context || ComIdentity(context) != target.context ||
      std::chrono::steady_clock::now() - target.armed_at > kUndoWindow)
    return;
  PostCommitCorrection(context, ipc::kCorrectionKindUndo, std::move(target.reading),
                       std::move(target.surface), std::nullopt, std::nullopt,
                       std::move(target.exposure_observation_id));
}

void TextService::PostCommitCorrection(ITfContext* context, std::string_view kind,
                                       std::string reading, std::string rejected_surface,
                                       std::optional<std::string> selected_surface,
                                       std::optional<TfEditCookie> edit_cookie,
                                       std::optional<std::string> target_observation_id) {
  if (!ipc_host_commit_correction_.load(std::memory_order_relaxed) || !context || reading.empty() ||
      rejected_surface.empty())
    return;
  try {
    // The same event privacy as CommitObservation, decided now: a secure or
    // learning-denied context sends nothing (PostIpcSend also drops it).
    const auto privacy = ResolvePrivacy(context, false, edit_cookie);
    if (privacy.secure || !privacy.learning_allowed) return;
    ipc::CommitCorrectionRequest request;
    request.kind = std::string(kind);
    request.reading = std::move(reading);
    request.rejected_surface = std::move(rejected_surface);
    request.selected_surface = std::move(selected_surface);
    request.timestamp_ms =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count());
    // A fresh id per correction: reusing the commit's id would make the Host
    // drop the correction as a resend of that commit.
    request.observation_id = NextCommitObservationId();
    if (!request.observation_id.empty())
      request.target_observation_id = std::move(target_observation_id);
    request.secure = false;
    request.learning_allowed = true;
    request.app = AppToSend(request.secure, request.learning_allowed);
    PostIpcSend(ipc::MessageType::CommitCorrection, ipc::BuildCommitCorrectionRequest(request),
                true);
  } catch (...) {
    // Best effort like the observation it corrects; the key is not affected.
  }
}

void TextService::PrepareTypoCommit(const std::string& reading) {
  pending_typo_commit_.reset();
  // The commit callback evaluates privacy with its edit cookie before writing.
  if (!batch_learning_allowed_ || reading.empty()) {
    typo_tracker_.Reset();
    return;
  }
  pending_typo_commit_ = PendingTypoCommit{
      typo_tracker_, reading, typo_observation_generation_.load(std::memory_order_relaxed)};
}

void TextService::CompleteTypoCommit(std::optional<PendingTypoCommit> pending,
                                     bool committed) noexcept {
  pending_typo_commit_.reset();
  if (!pending || !committed ||
      pending->generation != typo_observation_generation_.load(std::memory_order_relaxed) ||
      secure_input_.load(std::memory_order_relaxed) ||
      !typo_learning_allowed_.load(std::memory_order_relaxed)) {
    typo_tracker_.Reset();
    return;
  }
  try {
    auto pair = pending->tracker.Commit(pending->reading);
    typo_tracker_ = std::move(pending->tracker);
    if (!pair) return;
    ipc::ObserveTypoRequest request;
    request.wrong_reading = std::move(pair->wrong_reading);
    request.correct_reading = std::move(pair->correct_reading);
    request.timestamp_ms =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count());
    request.secure = false;
    request.learning_allowed = true;
    PostIpcSend(ipc::MessageType::ObserveTypo, ipc::BuildObserveTypoRequest(request), false);
  } catch (...) {
    // Text is already committed. Best-effort learning must never cause a retry.
    typo_tracker_.Reset();
  }
}

HRESULT TextService::ApplyPendingCorrectedReading(ITfContext* context) {
  // Segment-editing-spec §5.1: a resized first segment keeps its reading; the
  // answer of its query is judged where it is taken (ApplySegmentCandidatesFromCache).
  if (ResizingSegment()) return S_OK;
  std::optional<CorrectedReadingResult> pending;
  {
    std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
    if (!corrected_reading_result_) return S_OK;
    pending = std::move(corrected_reading_result_);
    corrected_reading_result_.reset();
    if (!IsFreshQueryResult(ipc_has_request_, ipc_pending_id_, pending->request_id) ||
        CurrentPreeditSurface() != pending->reading)
      return S_OK;
  }
  if (!context || !SameComIdentity(context, active_context_) || committing_ ||
      ResolvePrivacy(context, false).secure)
    return S_OK;
  auto previous_state = input_state_;
  auto previous_kana = preedit_kana_;
  auto previous_romaji = romaji_;
  auto previous_marked = core_marked_surface_;
  auto previous_live_reading = live_display_reading_;
  const bool previous_whole_observable = live_display_whole_observable_;
  input_state_ = input_state_.WithCorrectedReading(pending->corrected_reading);
  preedit_kana_ = pending->corrected_reading;
  romaji_.Reset();
  // Keep the displayed live surface so CommitAsIs can restore it after Core
  // emits the corrected reading. Only the live reading needs rebasing here.
  const bool displaying_live_surface = !live_display_surface_.empty() &&
                                       core_marked_surface_ == live_display_surface_ &&
                                       live_display_reading_ == pending->reading;
  if (core_input_active_ && input_state_.kind() != core::InputStateKind::Selecting &&
      !displaying_live_surface)
    core_marked_surface_ = pending->corrected_reading;
  if (live_display_reading_ == pending->reading) {
    live_display_reading_ = pending->corrected_reading;
    // The displayed surface was converted from the reading before the correction.
    live_display_whole_observable_ = false;
  }
  const HRESULT hr = RequestPreeditUpdate(context);
  if (hr == E_OUTOFMEMORY) {
    input_state_ = std::move(previous_state);
    preedit_kana_ = std::move(previous_kana);
    romaji_ = std::move(previous_romaji);
    core_marked_surface_ = std::move(previous_marked);
    live_display_reading_ = std::move(previous_live_reading);
    live_display_whole_observable_ = previous_whole_observable;
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    if (!corrected_reading_result_) corrected_reading_result_ = std::move(pending);
    return hr;
  }
  return S_OK;
}

void TextService::ClearTextStateForLifecycle() {
  ClearPrediction();
  UnadviseCompositionMouseSink();
  if (composition_range_) {
    composition_range_->Release();
    composition_range_ = nullptr;
  }
  if (terminated_composition_range_) {
    terminated_composition_range_->Release();
    terminated_composition_range_ = nullptr;
  }
  terminated_composition_surface_.clear();
  terminated_composition_previous_surface_.clear();
  terminated_composition_after_app_edit_ = false;
  external_edit_end_pending_ = false;
  composition_range_surface_.clear();
  composition_range_readback_.reset();
  terminated_focus_cleanup_pending_ = false;
  bracket_test_context_ = nullptr;
  bracket_composition_ = false;
  preedit_kana_.clear();
  romaji_.Reset();
  core_marked_surface_.clear();
  live_display_reading_.clear();
  live_display_surface_.clear();
  live_display_segments_.clear();
  live_display_auto_punctuation_ = false;
  live_carries_.clear();
  DropClosedSelection();
  core_input_active_ = true;
  ClearBatchState();
  committing_ = false;
  commit_readings_.clear();
  commit_surface_.clear();
  pending_commit_observation_.reset();
  ClearCommitContext();
  segment_query_.reset();
  whole_reading_candidates_.clear();
  partial_commit_.reset();
  completed_partial_commit_.reset();
  // Last, as it copies the state and may throw: no text is left to be written
  // back by then (DEV-2721).
  input_state_ = input_state_.Reset();
}

namespace {
bool ContextBelongsToDocumentMgr(ITfContext* target, ITfDocumentMgr* document_mgr) {
  if (!document_mgr || !target) return false;

  ITfDocumentMgr* target_document_mgr = nullptr;
  if (SUCCEEDED(target->GetDocumentMgr(&target_document_mgr)) && target_document_mgr) {
    const bool owns_target = SameComIdentity(target_document_mgr, document_mgr);
    target_document_mgr->Release();
    if (owns_target) return true;
  }

  ITfContext* context = nullptr;
  if (SUCCEEDED(document_mgr->GetTop(&context)) && context) {
    const bool is_target = SameComIdentity(context, target);
    context->Release();
    if (is_target) return true;
  }
  context = nullptr;
  if (SUCCEEDED(document_mgr->GetBase(&context)) && context) {
    const bool is_target = SameComIdentity(context, target);
    context->Release();
    if (is_target) return true;
  }
  return false;
}

// DEV-1928: how long after the first key a document switch still carries it.
// Excel switched 10 to 200 ms after the key; a focus move a person makes is
// expected to come later.
constexpr std::chrono::milliseconds kFirstKeyCarryWindow{500};
}  // namespace

bool TextService::ActiveContextBelongsToDocumentMgr(ITfDocumentMgr* document_mgr) const {
  return ContextBelongsToDocumentMgr(active_context_, document_mgr);
}

bool TextService::CarriedOriginBelongsToDocumentMgr(ITfDocumentMgr* document_mgr) const {
  return ContextBelongsToDocumentMgr(carried_origin_context_, document_mgr);
}

// DEV-2971: a live conversion setting switched since the last draw changes what
// CurrentDisplayedPreeditSurface draws next, not what the document shows.
std::string TextService::ShownSurfaceWithoutAKey(bool* omit_reading) const {
  // Core also selects a candidate whose window has closed; neither follows the setting.
  const auto kind = input_state_.kind();
  if (!secure_input_.load(std::memory_order_relaxed) &&
      (!core_input_active_ || kind == core::InputStateKind::Composing ||
       kind == core::InputStateKind::Previewing)) {
    const std::string reading = DrawnReading();
    if (auto shown = ShownTextToCommit(reading, reading)) {
      if (omit_reading) *omit_reading = shown->omit_reading;
      return std::move(shown->surface);
    }
  }
  return CurrentDisplayedPreeditSurface(omit_reading);
}

// DEV-1743: the converted text a composition shows (the live conversion, the
// highlighted candidate, the batch segments), or empty when it shows the
// reading. Input no composition shows yet has nothing else to commit.
std::string TextService::LifecycleShownSurface(bool* omit_reading) const {
  if (!composition_ || committing_ || !terminated_composition_surface_.empty()) return {};
  std::string shown = ShownSurfaceWithoutAKey(omit_reading);
  if (shown == CurrentPreeditSurface()) return {};
  return shown;
}

void TextService::CommitPendingSegmentAsWhole() {
  if (partial_commit_ && !commit_readings_.empty())
    commit_readings_.front().suffix = partial_commit_->remaining;
  partial_commit_.reset();
}

void TextService::CaptureBatchReadings() {
  commit_readings_.clear();
  for (size_t i = 0; i < shown_batch_segments_.size(); ++i) {
    const auto& segment = shown_batch_segments_[i];
    const auto selection = i == batch_segment_cursor_ ? static_cast<size_t>(selected_candidate_idx_)
                                                      : batch_segment_selections_[i];
    if (selection < segment.candidates.size())
      commit_readings_.push_back({segment.candidates[selection], {}});
    else
      commit_readings_.push_back(PlainReading(segment.reading, segment.reading));
  }
}

// The reading a lifecycle commit writes, pending romaji included.
std::string TextService::PendingReadingToCommit() const {
  if (!batch_raw_romaji_.empty()) return BatchReadingForConversion();
  std::string reading = preedit_kana_;
  if (romaji_.HasPending()) {
    auto romaji_preview = romaji_;
    reading += romaji_preview.Flush();
  }
  return reading;
}

bool TextService::RequestLifecycleCommitOrEndComposition(ITfContext* context,
                                                         const std::string& shown_surface) {
  if (bracket_composition_) {
    return SUCCEEDED(BracketEditSession::Finish(*this, context, client_id_, false));
  }
  // Segment-editing-spec §4: a waiting partial commit is committed whole, the
  // remaining reading as typed, like the text any lifecycle commit shows.
  CommitPendingSegmentAsWhole();
  std::string pending_surface;
  if (committing_) {
    pending_surface = commit_surface_;
  } else if (!terminated_composition_surface_.empty()) {
    pending_surface = terminated_composition_surface_;
  } else if (!shown_surface.empty()) {
    pending_surface = shown_surface;
  } else {
    pending_surface = PendingReadingToCommit();
  }
  const bool has_lifecycle_commit_surface = committing_ || !pending_surface.empty();
  if (!composition_ && !has_lifecycle_commit_surface) return true;
  if (!context) return false;
  if (!terminated_composition_surface_.empty()) terminated_focus_cleanup_pending_ = true;

  const std::string saved_preedit = preedit_kana_;
  const bool saved_committing = committing_;
  const std::string saved_commit_surface = commit_surface_;

  const bool commit_without_composition = composition_ == nullptr;
  if (has_lifecycle_commit_surface) {
    committing_ = true;
    commit_surface_ = pending_surface;
    preedit_kana_.clear();
  } else {
    // The empty-preedit edit session ends the TSF composition without replacing
    // its range text, so focus loss/Deactivate auto-commits the current preedit
    // as specified in docs/tsf-deep-integration-spec.md §4.3.
    preedit_kana_.clear();
    committing_ = false;
    commit_surface_.clear();
  }

  std::erase(carried_from_contexts_, ComIdentity(context));
  ITfEditSession* edit = NewComBoundaryObject<EditSession>(this, context);
  if (!edit) {
    preedit_kana_ = saved_preedit;
    committing_ = saved_committing;
    commit_surface_ = saved_commit_surface;
    RuntimeLog(azookey::logging::RuntimeLogLevel::Error,
               "lifecycle_cleanup_edit_session_allocation_failed",
               {{"error_code", SafeLogText("business")}});
    return false;
  }
  HRESULT hr_session = E_FAIL;
  const HRESULT hr =
      context->RequestEditSession(client_id_, edit, TF_ES_SYNC | TF_ES_READWRITE, &hr_session);
  edit->Release();

  const bool completed = SUCCEEDED(hr) && SUCCEEDED(hr_session) &&
                         (commit_without_composition ? (!committing_ && commit_surface_.empty())
                                                     : (composition_ == nullptr));
  if (!completed) {
    preedit_kana_ = saved_preedit;
    if (!saved_committing && pending_surface == shown_surface && !shown_surface.empty()) {
      // The candidate state is gone, so the retry commits the shown text as a
      // queued commit, not the reading. It is observed nowhere (DEV-1743).
      committing_ = true;
      commit_surface_ = shown_surface;
      pending_commit_observation_.reset();
      SetCommitContext(context);
    } else {
      committing_ = saved_committing;
      commit_surface_ = saved_commit_surface;
    }
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
               "lifecycle_cleanup_edit_session_incomplete");
  }
  return completed;
}

void TextService::CleanupForLifecycleLoss(ITfContext* context, bool release_active_context,
                                          LifecycleCleanupFailurePolicy failure_policy,
                                          bool keep_unshown_input) {
  // DEV-2733: the held first key is committed or carried below.
  first_key_hold_timer_.Cancel(kFirstKeyHoldSlot);
  EndProofreadMark();
  ++lifecycle_epoch_;
  InvalidateCandidateExposure();
  ResetTypoTracking();
  // Taken before the candidate state and the final punctuation hold are
  // cleared below; spec §4.3 commits what the composition shows.
  bool omit_reading = false;
  const std::string shown_surface = LifecycleShownSurface(&omit_reading);
  if (!committing_) {
    commit_readings_.clear();
    if (composition_ && !bracket_composition_ && emoji_mode_ == EmojiMode::Inactive &&
        !immersive_mode_ && !secure_input_.load(std::memory_order_relaxed)) {
      const auto remaining = input_state_.RemainingReading();
      if (ShowsBatchSegments()) {
        CaptureBatchReadings();
      } else if (!input_state_.awaiting_segment_candidates() &&
                 (candidate_ui_.IsShowing() || closed_selection_reading_) &&
                 selected_candidate_idx_ >= 0 &&
                 static_cast<size_t>(selected_candidate_idx_) < shown_candidates_.size() &&
                 shown_candidates_[selected_candidate_idx_].field.surface + remaining ==
                     shown_surface) {
        commit_readings_ = {{shown_candidates_[selected_candidate_idx_].field, remaining}};
      } else if (!input_state_.awaiting_segment_candidates() && !shown_surface.empty() &&
                 shown_surface == live_display_surface_ &&
                 live_display_reading_ == CurrentPreeditSurface()) {
        commit_readings_ = LiveReadings(live_display_segments_, shown_surface,
                                        live_display_reading_, live_display_auto_punctuation_);
      } else if (input_state_.awaiting_segment_candidates() || shown_surface.empty() ||
                 !omit_reading) {
        auto pending = romaji_;
        const auto reading = batch_raw_romaji_.empty() ? preedit_kana_ + pending.Flush()
                                                       : BatchReadingForConversion();
        commit_readings_.push_back(PlainReading(reading, reading));
      }
    }
  }
  // A commit this loss finishes ends without a key, so the keys waiting for
  // its retry are dropped (DEV-1750), and so are the keys the candidate window
  // waited with (DEV-1813), unless the input moves on: they go with it, those a
  // replay has yet to run too (DEV-2886). A refused full-width space is dropped
  // (spec §3.7).
  retry_waiting_keys_.clear();
  if (keep_unshown_input) {
    if (!replaying_window_keys_.empty()) ++replaying_window_key_moves_;
    window_waiting_keys_.insert(window_waiting_keys_.end(), replaying_window_keys_.begin(),
                                replaying_window_keys_.end());
    for (auto& waiting : window_waiting_keys_) waiting.context = nullptr;
  } else {
    window_waiting_keys_.clear();
  }
  // A cleanup that keeps the context is a replayed key's own; the rest go on.
  if (keep_unshown_input || release_active_context) replaying_window_keys_.clear();
  full_width_space_context_.Reset();
  // A commit finished here, now or by a later edit session, is forced by the
  // focus or lifecycle loss and must not reopen the undo window.
  if (pending_commit_observation_) pending_commit_observation_->arms_undo = false;
  recent_character_form_commit_.reset();
  // Nor a commit undo (commit-undo-spec §4.1, §4.2): the focus, off and
  // alphanumeric changes all come through here.
  DropCommitUndoTarget("lifecycle");
  pending_undo_correction_.reset();
  undo_key_repeat_guard_ = false;
  ClearReconversionState();
  if (reconversion_cache_context_) {
    reconversion_cache_context_->Release();
    reconversion_cache_context_ = nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    reconversion_cache_surface_.clear();
    reconversion_cache_candidates_.clear();
    reconversion_cache_reading_.clear();
  }
  // A refused commit below leaves the composition with its selection.
  ClearCandidateStateForLifecycle(/*keep_selection=*/true);
  CancelPendingQueriesForLifecycle();

  ITfContext* cleanup_context = context ? context : active_context_;
  if (keep_unshown_input) {
    // The caller carries the input to the next document (DEV-1637), or on to
    // another one before it shows (DEV-2353). The window query cancelled above
    // brings no answer, so the input stops waiting for it, or every later key
    // would wait too (DEV-2733).
    if (input_state_.awaiting_candidates())
      input_state_ = input_state_.HandleCandidatesArrived({}).next;
  } else if (CarriesUnshownInput()) {
    // Input carried over a document switch is still not shown anywhere, so a
    // second loss drops it instead of committing it.
    DropCarriedInput();
  } else if (RequestLifecycleCommitOrEndComposition(cleanup_context, shown_surface)) {
    ClearTextStateForLifecycle();
  } else {
    if (failure_policy == LifecycleCleanupFailurePolicy::PreserveComposition) {
      // Focus/context loss can race with transient TSF lock denial. Keep the
      // active context/composition so a later accepted session or termination
      // callback can finish the lifecycle cleanup.
      return;
    }
    if (composition_) {
      core::EtwLogger::LogCompositionEnd(etw_composition_length_, false);
      composition_->Release();
      composition_ = nullptr;
      UnadviseCompositionMouseSink();
    }
    ClearTextStateForLifecycle();
  }

  if (release_active_context &&
      (!cleanup_context || SameComIdentity(cleanup_context, active_context_))) {
    if (active_context_) {
      active_context_->Release();
      active_context_ = nullptr;
    }
  }
}

// DEV-1637: Excel starts editing a cell on its first key and moves focus to
// the cell editor's document before the preedit session for that key runs.
// Input no document has shown yet has nothing to commit (spec section 4.2), so
// it moves to the focused document instead of landing in the old one as raw
// romaji. A composition already on screen still commits (section 4.3).
bool TextService::CanCarryUnshownInput(ITfDocumentMgr* focus) const {
  if (!focus || composition_ || committing_ || bracket_composition_ || carried_input_document_)
    return false;
  return HasCarryableInput();
}

// Plain input only: no commit, conversion, candidate or emoji state.
bool TextService::HasCarryableInput() const {
  if (!terminated_composition_surface_.empty() || emoji_mode_ != EmojiMode::Inactive ||
      batch_query_in_progress_ || !shown_batch_segments_.empty() || candidate_ui_.IsShowing())
    return false;
  const auto kind = input_state_.kind();
  // DEV-2733: with live conversion on, input is Previewing from its first key.
  // It is plain as long as no answer replaced the reading.
  const bool shows_reading = kind == core::InputStateKind::Previewing &&
                             CurrentDisplayedPreeditSurface() == CurrentPreeditSurface();
  if (kind != core::InputStateKind::Idle && kind != core::InputStateKind::Composing &&
      !shows_reading)
    return false;
  return !batch_raw_romaji_.empty() || !preedit_kana_.empty() || romaji_.HasPending();
}

// DEV-1928: Excel may also switch after the first key's preedit session ran,
// so its composition shows that one key in the old document. A switch that
// soon after the key that started the input carries it too, as long as the
// composition shows only the reading. Anything typed or shown after it, and a
// focus move a person makes later, commits as section 4.3 describes. Returns
// why it does not carry, as key_path_focus records it (DEV-2353), or nothing.
std::string_view TextService::ShownFirstKeyCarryBlocker(ITfDocumentMgr* focus) const {
  if (!focus) return "no_focus";
  if (const auto blocker = ShownFirstKeyBlocker(); !blocker.empty()) return blocker;
  if (ContextBelongsToDocumentMgr(active_context_, focus)) return "same_document";
  return {};
}

// The conditions that do not depend on the document focused next.
std::string_view TextService::ShownFirstKeyBlocker() const {
  if (!composition_ || !active_context_) return "not_shown";
  if (committing_ || bracket_composition_ || carried_input_document_) return "busy";
  if (!first_key_carry_deadline_ || std::chrono::steady_clock::now() > *first_key_carry_deadline_)
    return "window_closed";
  if (candidate_ui_.IsShowingPredictions() || !LifecycleShownSurface().empty() ||
      !HasCarryableInput())
    return "shown_other";
  return {};
}

// DEV-2733: Excel focuses no document for a few milliseconds before the cell
// editor's. The shown first key then stays where it is, still a composition,
// so nothing is lost and nothing is written twice whatever comes next: the
// next document takes it like a direct switch, and every other end (the
// window, a key, the focus leaving the thread, Deactivate, the document going
// away) commits it there as before. Without a timer to end it, no hold starts.
bool TextService::HoldShownFirstKey() {
  if (thread_focus_lost_ || !keyboard_open_ || alnum_mode_ || !ShownFirstKeyBlocker().empty() ||
      EvaluateInputGate(active_context_, client_id_, std::nullopt, true).secure)
    return false;
  const auto left = std::chrono::ceil<std::chrono::milliseconds>(*first_key_carry_deadline_ -
                                                                 std::chrono::steady_clock::now());
  if (!first_key_hold_timer_.Create(&TextService::FirstKeyHoldTrampoline, this) ||
      !first_key_hold_timer_.Arm(kFirstKeyHoldSlot,
                                 static_cast<uint32_t>(std::max<int64_t>(left.count(), 1))))
    return false;
  // Nothing asked for with the focus may show without it.
  ClearCandidateStateForLifecycle();
  CancelPendingQueriesForLifecycle();
  return true;
}

void TextService::FirstKeyHoldTrampoline(void* context, DelayedActionTimer::Slot) noexcept {
  try {
    if (!context) return;
    auto& service = *static_cast<TextService*>(context);
    StateAfter state_after{service};
    service.CommitHeldFirstKey();
  } catch (...) {
    LogComBoundaryException("TextService::FirstKeyHoldTrampoline", E_FAIL);
  }
}

// The end of a hold without a document switch. It may run outside the focus
// change and the key callback, where Word grants no sync lock (spec §2.4.1), so
// a refused commit then waits for an async session or the next key, as the
// user's own does. It is observed nowhere (DEV-1743). A switch that ends the
// hold leaves a refused composition as a direct switch does.
void TextService::CommitHeldFirstKey() {
  first_key_carry_deadline_.reset();
  CleanupForLifecycleLoss(active_context_, /*release_active_context=*/true,
                          LifecycleCleanupFailurePolicy::PreserveComposition);
  if (!composition_ || !active_context_ || committing_) return;
  committing_ = true;
  commit_surface_ = PendingReadingToCommit();
  pending_commit_observation_.reset();
  SetCommitContext(active_context_);
  (void)RequestCommitEditSession(active_context_);
}

// DEV-2353: Excel may move focus twice for the first key, through a document
// that never shows it. Within the first key's window, input taken back from
// where it showed moves on to the next document that would keep it, while
// that origin could still take it back. Returns why it does not, or nothing.
std::string_view TextService::CarriedInputMoveBlocker(ITfDocumentMgr* focus) {
  if (!carried_origin_context_ || !carried_first_key_deadline_) return "no_origin";
  if (!focus) return "no_focus";
  if (std::chrono::steady_clock::now() > *carried_first_key_deadline_) return "window_closed";
  if (EvaluateInputGate(carried_origin_context_, client_id_, std::nullopt, true).secure)
    return "origin_secure";
  if (!FocusedDocumentKeepsCarriedInput(focus)) return "focused_drops";
  return {};
}

// Shown input is taken back from the old document only when the focused one
// would keep it (ResolveCarriedInput), so it is never lost on both sides. A
// document without a context yet is decided by its next key, as for DEV-1637.
bool TextService::FocusedDocumentKeepsCarriedInput(ITfDocumentMgr* focus) {
  if (!keyboard_open_ || alnum_mode_) return false;
  ITfContext* top = nullptr;
  if (FAILED(focus->GetTop(&top)) || !top) return true;
  const bool secure = EvaluateInputGate(top, client_id_, std::nullopt, true).secure;
  top->Release();
  return !secure;
}

// Ends the composition in the old document with its text removed, keeping the
// input. Only a session run synchronously counts; otherwise the caller commits.
bool TextService::DiscardShownFirstKey(ITfContext* context) {
  ITfEditSession* edit = NewComBoundaryObject<EditSession>(this, context);
  if (!edit) return false;
  discarding_first_key_composition_ = true;
  HRESULT hr_session = E_FAIL;
  const HRESULT hr =
      context->RequestEditSession(client_id_, edit, TF_ES_SYNC | TF_ES_READWRITE, &hr_session);
  discarding_first_key_composition_ = false;
  edit->Release();
  if (FAILED(hr) || hr_session != S_OK || composition_) return false;
  // The range belongs to the old document; the next composition starts afresh.
  if (composition_range_) {
    composition_range_->Release();
    composition_range_ = nullptr;
  }
  composition_range_surface_.clear();
  composition_range_readback_.reset();
  return true;
}

// The window opens with the key that starts the input and closes with the
// next key or once the input is gone.
void TextService::TrackFirstKeyCarry(bool had_input, BOOL eaten) {
  const bool has_input =
      !batch_raw_romaji_.empty() || !preedit_kana_.empty() || romaji_.HasPending();
  if (had_input || !has_input) {
    first_key_carry_deadline_.reset();
  } else if (eaten) {
    first_key_carry_deadline_ = std::chrono::steady_clock::now() + kFirstKeyCarryWindow;
  }
}

// Until the carried input shows in a composition, each key keeps it only in
// the document it moved to, with the keyboard open there, and never in a field
// that is itself secure (a password scope or an app-disabled keyboard). Secure
// mode for the whole app covers both documents alike and does not drop it;
// the commit resolves privacy for the new context as usual.
void TextService::ResolveCarriedInput(ITfContext* context) {
  if (!CarriesUnshownInput()) return;
  const bool keep = ContextBelongsToDocumentMgr(context, carried_input_document_) &&
                    keyboard_open_ && !alnum_mode_ &&
                    !EvaluateInputGate(context, client_id_, std::nullopt, true).secure;
  if (!keep) DropCarriedInput();
}

// Shows the carried input in the focused document right away, so that input
// typed once and left alone is on screen like any other preedit. When the
// document has no context yet, or the session is not granted, the next key
// shows it.
void TextService::ShowCarriedInput(ITfDocumentMgr* focus) {
  ITfContext* top = nullptr;
  if (FAILED(focus->GetTop(&top)) || !top) return;
  ResolveCarriedInput(top);
  if (CarriesUnshownInput()) (void)RequestPreeditUpdate(top);
  top->Release();
}

// The carry ends once the input shows in a composition, is committed or
// becomes a bracket pair, or is erased; the usual lifecycle rules apply then.
bool TextService::CarriesUnshownInput() {
  if (!carried_input_document_) return false;
  if (!composition_ && !committing_ && !bracket_composition_ &&
      (!batch_raw_romaji_.empty() || !preedit_kana_.empty() || romaji_.HasPending()))
    return true;
  carried_input_document_->Release();
  carried_input_document_ = nullptr;
  ReleaseCarriedOrigin();
  return false;
}

// Ends a carry that never showed. Input taken back from the document it was
// shown in (DEV-1928) is committed there, as it was before the switch, when
// that document still takes input; otherwise, and for input never shown, it is
// dropped. The keys that moved with it (DEV-2886) are dropped either way.
void TextService::DropCarriedInput() {
  window_waiting_keys_.clear();
  if (carried_input_document_) {
    carried_input_document_->Release();
    carried_input_document_ = nullptr;
  }
  if (!ReturnCarriedInputToOrigin()) ClearTextStateForLifecycle();
}

bool TextService::ReturnCarriedInputToOrigin() {
  carried_first_key_deadline_.reset();
  ITfContext* origin = std::exchange(carried_origin_context_, nullptr);
  if (!origin) return false;
  const bool committed = keyboard_open_ && !alnum_mode_ &&
                         !EvaluateInputGate(origin, client_id_, std::nullopt, true).secure &&
                         RequestLifecycleCommitOrEndComposition(origin, {});
  origin->Release();
  if (committed) ClearTextStateForLifecycle();
  carried_input_returned_ = committed;
  return committed;
}

void TextService::ReleaseCarriedOrigin() {
  carried_first_key_deadline_.reset();
  if (carried_origin_context_) {
    carried_origin_context_->Release();
    carried_origin_context_ = nullptr;
  }
}

// --- Commit helpers (M5) ---

HRESULT TextService::CommitSelected(ITfContext* context) {
  if (!context) return S_OK;
  // A request that waits for its window is withdrawn below; what is learned is the selection.
  if (ShowsClosedSelection()) batch_learning_allowed_ = closed_selection_learning_allowed_;
  // Re-evaluate at commit time: focus, scope or settings may have changed
  // since the query or batch conversion that produced the selected candidate.
  // Every observation below must carry this commit's privacy decision.
  const auto privacy = ResolvePrivacy(context, false);
  const bool secure = privacy.secure;
  const bool multi_segment = shown_batch_segments_.size() > 1;
  const std::string batch_surface =
      multi_segment ? CurrentDisplayedPreeditSurface() : std::string{};
  // commit-undo-spec §4.1: batch input and the emoji search are not undone.
  const bool records_undo =
      batch_raw_romaji_.empty() && emoji_mode_ == EmojiMode::Inactive && !bracket_composition_;
  const std::string raw_romaji = english_raw_romaji_;
  PendingCommitObservation batch_observation;
  batch_observation.secure = secure;
  batch_observation.learning_allowed = privacy.learning_allowed && batch_learning_allowed_;
  if (multi_segment) {
    for (size_t i = 0; i < shown_batch_segments_.size(); ++i) {
      const auto& segment = shown_batch_segments_[i];
      const auto selected = i == batch_segment_cursor_
                                ? static_cast<size_t>(selected_candidate_idx_)
                                : batch_segment_selections_[i];
      if (selected < segment.candidates.size()) {
        auto alternatives = segment.candidates;
        auto candidate = alternatives[selected];
        alternatives.erase(alternatives.begin() + static_cast<std::ptrdiff_t>(selected));
        batch_observation.segments.push_back(
            {segment.reading, std::move(candidate), std::move(alternatives), {}});
      }
    }
  }

  commit_readings_.clear();
  if (multi_segment && !secure && !immersive_mode_) CaptureBatchReadings();

  // Use the snapshot taken when Space opened the window so that a late
  // QueryCandidates response cannot silently alter what gets committed.
  TipCandidate chosen;
  std::vector<TipCandidate> shown = shown_candidates_;
  if (!shown_candidates_.empty() && selected_candidate_idx_ >= 0 &&
      selected_candidate_idx_ < static_cast<int>(shown_candidates_.size())) {
    chosen = shown_candidates_[selected_candidate_idx_];
  }
  auto exposure =
      multi_segment || secure || !privacy.learning_allowed || selected_candidate_idx_ < 0
          ? std::nullopt
          : CaptureCommitExposure(static_cast<size_t>(selected_candidate_idx_));
  shown_candidates_.clear();
  {
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidates_.clear();
    candidate_window_show_pending_ = false;
  }
  const std::string reading =
      batch_raw_romaji_.empty() ? preedit_kana_ : BatchReadingForConversion();

  candidate_ui_.EndUI();
  selected_candidate_idx_ = 0;

  // M10: drop the queued QC and cancel the in-flight one so the host can abort
  // early.
  // Also bump ipc_pending_id_ so any response already en-route fails the
  // staleness check (req_id == ipc_pending_id_) even if no new request is
  // queued after this commit.
  {
    std::lock_guard<std::mutex> lk(ipc_mtx_);
    bool need_notify = false;
    ipc_has_request_ = false;
    if (ipc_inflight_id_ != 0) {
      ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                                 false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
      ipc_inflight_window_query_id_ = 0;
      need_notify = true;
    }
    ++ipc_pending_id_;
    TrimIpcSendQueueLocked();
    if (need_notify) ipc_cv_.notify_one();
  }

  commit_surface_ = multi_segment                  ? batch_surface
                    : chosen.field.surface.empty() ? reading
                                                   : chosen.field.surface;
  committing_ = true;
  SetCommitContext(context);
  if (!multi_segment && !secure && !immersive_mode_) {
    if (chosen.field.surface.empty()) {
      commit_readings_.push_back(PlainReading(reading, reading));
    } else {
      commit_readings_.push_back({chosen.field, {}});
    }
  }
  if (multi_segment) {
    pending_commit_observation_ = std::move(batch_observation);
  } else if (!chosen.field.surface.empty() && !reading.empty() && !chosen.local &&
             chosen.field.source != "symbol" && chosen.field.source != "emoji") {
    const bool learning = privacy.learning_allowed && batch_learning_allowed_;
    auto turned_down = TurnedDownEnglish(shown, chosen.field);
    if (UsableCandidateSegments(chosen.field)) {
      // M63-B section 11: one observation per segment, each from the Host's
      // own strings; an English segment keeps its raw romaji and tag.
      PendingCommitObservation observed{reading, chosen.field, {}, {}, secure, learning};
      observed.per_section_mixed_english = true;
      for (const auto& segment : chosen.field.segments) {
        PendingCommitObservation part;
        part.reading = segment.reading;
        part.chosen.surface = segment.surface;
        part.chosen.reading = segment.reading;
        part.chosen.score = segment.score;
        part.chosen.source = chosen.field.source;
        part.chosen.tag = segment.tag;
        part.secure = secure;
        part.learning_allowed = learning;
        observed.segments.push_back(std::move(part));
      }
      // The turned-down English joins a Japanese segment's shown.
      for (auto& part : observed.segments) {
        if (part.chosen.tag == kEnglishCandidateTag) continue;
        part.shown = std::move(turned_down);
        break;
      }
      pending_commit_observation_ = std::move(observed);
    } else {
      auto fields = HostCandidateFields(shown);
      fields.insert(fields.end(), std::make_move_iterator(turned_down.begin()),
                    std::make_move_iterator(turned_down.end()));
      pending_commit_observation_ = PendingCommitObservation{ObservedReading(reading, chosen.field),
                                                             chosen.field,
                                                             std::move(fields),
                                                             {},
                                                             secure,
                                                             learning};
      if (learning) pending_commit_observation_->exposure = std::move(exposure);
    }
  } else {
    pending_commit_observation_.reset();
  }
  // AI output can contain generated punctuation without a reading alignment.
  // "fallback" is the reading offered because no conversion was available
  // (Host silent, unreachable, or empty); it carries nothing to learn.
  if (!privacy.learning_allowed || !batch_learning_allowed_ || chosen.field.source == "llm" ||
      chosen.field.source == "privacy-fallback" || chosen.field.source == "fallback" ||
      (pending_commit_observation_ &&
       std::any_of(pending_commit_observation_->segments.begin(),
                   pending_commit_observation_->segments.end(), [](const auto& segment) {
                     return segment.chosen.source == "llm" ||
                            segment.chosen.source == "privacy-fallback" ||
                            segment.chosen.source == "fallback";
                   })))
    pending_commit_observation_.reset();
  // Defer clearing preedit and recording learning until the synchronous commit
  // edit session has actually completed.  A request accepted asynchronously is
  // not enough: SetText/EndComposition may still fail and the user input must
  // stay retryable.
  // Log at selection time on the owner thread, before an asynchronous commit
  // can cross a context transition. No mutable process-wide permission is used.
  RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "conversion_selected",
             {{"reading", SafeLogText(reading)}, {"surface", SafeLogText(commit_surface_)}},
             {secure, privacy.detailed_logging_allowed});
  const std::string committed_surface = commit_surface_;
  PrepareTypoCommit(reading);
  const HRESULT commit_hr = RequestCommitEditSession(context);
  if (SUCCEEDED(commit_hr)) {
    recent_character_form_commit_ = CharacterFormEditSession::CaptureRecentCommit(
        context, client_id_, reading, committed_surface);
    preedit_kana_.clear();
    romaji_.Reset();
    live_display_reading_.clear();
    live_display_surface_.clear();
    live_display_segments_.clear();
    live_display_auto_punctuation_ = false;
    live_carries_.clear();
    if (!core_action_in_progress_) {
      input_state_ = input_state_.Reset();
      core_marked_surface_.clear();
    }
    ClearBatchState();
    if (records_undo && !multi_segment)
      RecordCommitUndoTarget(context, reading, committed_surface, raw_romaji);
  } else if (!committing_) {
    commit_surface_.clear();
    pending_commit_observation_.reset();
  }
  return commit_hr == E_OUTOFMEMORY ? commit_hr : S_OK;
}

HRESULT TextService::CommitPreeditAsIs(ITfContext* context, bool observe_live, bool drawn_by_core) {
  if (!context) return S_OK;
  // commit-undo-spec §4.1: batch input and the emoji query are not undone.
  const bool records_undo =
      batch_raw_romaji_.empty() && emoji_mode_ == EmojiMode::Inactive && !bracket_composition_;
  const std::string raw_romaji = english_raw_romaji_;

  const std::string typed = CurrentPreeditSurface();
  std::string surface;
  if (!batch_raw_romaji_.empty()) {
    surface = BatchReadingForConversion();
  } else {
    // Flush any pending romaji first.
    const std::string flushed = romaji_.Flush();
    preedit_kana_ += flushed;
    surface = preedit_kana_;
  }

  if (surface.empty()) return S_OK;
  const std::string reading = surface;
  std::optional<ShownCommitText> shown;
  if (batch_raw_romaji_.empty() && emoji_mode_ == EmojiMode::Inactive)
    shown = ShownTextToCommit(typed, reading, drawn_by_core);
  if (shown) surface = shown->surface;
  const bool shows_live_answer = shown && shown->answered;

  candidate_ui_.EndUI();
  selected_candidate_idx_ = 0;
  {
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidates_.clear();
    candidate_window_show_pending_ = false;
  }

  // M10: drop the queued QC and cancel the in-flight one; bump pending_id to
  // invalidate any response already en-route (mirrors CommitSelected logic).
  {
    std::lock_guard<std::mutex> lk(ipc_mtx_);
    bool need_notify = false;
    ipc_has_request_ = false;
    if (ipc_inflight_id_ != 0) {
      ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                                 false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
      ipc_inflight_window_query_id_ = 0;
      need_notify = true;
    }
    ++ipc_pending_id_;
    TrimIpcSendQueueLocked();
    if (need_notify) ipc_cv_.notify_one();
  }

  commit_surface_ = surface;
  committing_ = true;
  SetCommitContext(context);
  commit_readings_.clear();
  if (emoji_mode_ == EmojiMode::Inactive) {
    if (shows_live_answer)
      commit_readings_ =
          LiveReadings(live_display_segments_, surface, reading, live_display_auto_punctuation_);
    else if (!shown || !shown->omit_reading)
      commit_readings_.push_back(PlainReading(surface, reading));
  }
  pending_commit_observation_.reset();
  if (observe_live && shows_live_answer) AdoptLiveCommitObservation(context);
  // Same deferred-clear pattern as CommitSelected: preserve preedit until the
  // synchronous commit edit session has actually completed.
  const std::string committed_surface = commit_surface_;
  PrepareTypoCommit(reading);
  const HRESULT commit_hr = RequestCommitEditSession(context);
  if (SUCCEEDED(commit_hr)) {
    recent_character_form_commit_ = CharacterFormEditSession::CaptureRecentCommit(
        context, client_id_, reading, committed_surface);
    preedit_kana_.clear();
    romaji_.Reset();
    live_display_reading_.clear();
    live_display_surface_.clear();
    live_display_segments_.clear();
    live_display_auto_punctuation_ = false;
    live_carries_.clear();
    if (!core_action_in_progress_) {
      input_state_ = input_state_.Reset();
      core_marked_surface_.clear();
    }
    ClearBatchState();
    if (records_undo) RecordCommitUndoTarget(context, reading, committed_surface, raw_romaji);
  } else if (!committing_) {
    commit_surface_.clear();
    pending_commit_observation_.reset();
  }
  return commit_hr == E_OUTOFMEMORY ? commit_hr : S_OK;
}

// Spec §3.6 (DEV-1812): the whole reading, not the candidate or the live
// conversion shown, in the form of the key. Batch input commits the kana of its
// raw input, or the raw input itself for the roman forms. Otherwise the roman
// forms spell the romaji typed while it still spells the reading by the M60
// rule (inline-english-candidate-spec §4.1) on the built-in table, and core
// respells the kana in Hepburn when it does not.
HRESULT TextService::CommitReadingInForm(ITfContext* context, core::CommitForm form) {
  if (!context) return S_OK;
  std::string reading;
  std::string typed_romaji;
  if (!batch_raw_romaji_.empty()) {
    reading = BatchReadingForConversion();
    typed_romaji = batch_raw_romaji_;
  } else {
    // Romaji typed before a Backspace is trimmed as Space trims it.
    if (!candidate_ui_.IsShowing()) SyncEnglishRawRomaji();
    preedit_kana_ += romaji_.Flush();
    reading = preedit_kana_;
    if (!romaji_.HasCustomTable()) typed_romaji = EnglishRawRomajiFor(reading);
  }
  if (reading.empty()) return S_OK;
  // commit-undo-spec §5: the reading comes back, not the form; batch input is not undone.
  const bool records_undo = batch_raw_romaji_.empty();
  const std::string raw_romaji = english_raw_romaji_;
  const bool roman =
      form == core::CommitForm::FullwidthRoman || form == core::CommitForm::HalfwidthRoman;
  const std::string surface =
      core::BuildCommitForm(reading, form, roman ? typed_romaji : std::string{});

  // The predictions belong to the reading being committed; a window left over
  // would take the next Tab or Esc.
  ClearPrediction();
  candidate_ui_.EndUI();
  selected_candidate_idx_ = 0;
  shown_candidates_.clear();
  {
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidates_.clear();
    candidate_window_show_pending_ = false;
  }
  // M10: drop the queued query and cancel the in-flight one like the other
  // commits.
  {
    std::lock_guard<std::mutex> lk(ipc_mtx_);
    bool need_notify = false;
    ipc_has_request_ = false;
    if (ipc_inflight_id_ != 0) {
      ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                                 false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
      ipc_inflight_window_query_id_ = 0;
      need_notify = true;
    }
    ++ipc_pending_id_;
    TrimIpcSendQueueLocked();
    if (need_notify) ipc_cv_.notify_one();
  }

  commit_surface_ = surface;
  committing_ = true;
  SetCommitContext(context);
  pending_commit_observation_.reset();
  commit_readings_.clear();
  if (form != core::CommitForm::FullwidthRoman && form != core::CommitForm::HalfwidthRoman)
    commit_readings_.push_back(PlainReading(surface, reading));
  // Only the katakana forms are learned: hiragana is the reading as is, and
  // roman text must not join the candidates of a kana reading.
  if (form == core::CommitForm::Katakana || form == core::CommitForm::HalfwidthKatakana) {
    const auto privacy = ResolvePrivacy(context, false);
    if (privacy.learning_allowed && batch_learning_allowed_) {
      ipc::CandidateField chosen;
      chosen.surface = surface;
      chosen.reading = reading;
      chosen.source = "heuristic";
      pending_commit_observation_ =
          PendingCommitObservation{reading, std::move(chosen), {}, {}, privacy.secure, true};
    }
  }
  const std::string committed_surface = commit_surface_;
  PrepareTypoCommit(reading);
  const HRESULT commit_hr = RequestCommitEditSession(context);
  if (SUCCEEDED(commit_hr)) {
    // CommitForm follows the order of the NonConvert cycle (spec §3.2).
    recent_character_form_commit_ = CharacterFormEditSession::CaptureRecentCommit(
        context, client_id_, reading, committed_surface, static_cast<size_t>(form));
    preedit_kana_.clear();
    romaji_.Reset();
    live_display_reading_.clear();
    live_display_surface_.clear();
    live_display_segments_.clear();
    live_display_auto_punctuation_ = false;
    live_carries_.clear();
    input_state_ = input_state_.Reset();
    core_marked_surface_.clear();
    ClearBatchState();
    if (records_undo) RecordCommitUndoTarget(context, reading, committed_surface, raw_romaji);
  } else if (!committing_) {
    commit_surface_.clear();
    pending_commit_observation_.reset();
  }
  return commit_hr == E_OUTOFMEMORY ? commit_hr : S_OK;
}

// --- Partial commit (M66, docs/segment-editing-spec.md §6) ---

core::HandleResult TextService::CommitShownSegmentResult() const {
  // The actions core gives a key typed over the resized segment before the
  // key starts the next reading (InputState::CommitCandidate).
  const auto& candidates = input_state_.candidates();
  const size_t index = input_state_.selected_index();
  if (index >= candidates.size()) return {{}, input_state_};
  const std::string& surface = candidates[index].surface;
  return {
      {core::HideCandidateWindow{},
       core::ReplaceMarkedText{surface + input_state_.RemainingReading()}, core::CommitMarkedText{},
       core::ObserveCommit{input_state_.FirstSegmentReading(), surface}},
      input_state_.Reset()};
}

HRESULT TextService::ApplyPartialCommitResult(ITfContext* context, core::HandleResult result) {
  std::string surface;
  for (const auto& action : result.actions)
    if (const auto* first = std::get_if<core::CommitFirstSegment>(&action))
      surface = first->surface;
  // §8: the first segment's observation, from the list its window showed.
  commit_readings_.clear();
  pending_commit_observation_.reset();
  bool preedit_update_needed = false;
  bool commit_pending = false;
  for (const auto& action : result.actions)
    if (std::holds_alternative<core::ObserveCommit>(action))
      (void)ApplyClientAction(context, action, preedit_update_needed, commit_pending);
  if (commit_readings_.empty())
    commit_readings_.push_back(PlainReading(surface, input_state_.FirstSegmentReading()));
  auto observation = std::exchange(pending_commit_observation_, std::nullopt);
  // The window closes with the commit; the remaining reading's query waits for it.
  std::erase_if(result.actions, [](const core::ClientAction& action) {
    return !std::holds_alternative<core::QueryCandidates>(action);
  });
  return CommitFirstSegment(context, std::move(surface), std::move(result), std::move(observation));
}

HRESULT TextService::CommitFirstSegmentInForm(ITfContext* context, core::CommitForm form,
                                              const core::UserActionEvent& event) {
  // A key typed while the segment's candidates are awaited waits for them.
  if (!context || input_state_.awaiting_segment_candidates()) return S_OK;
  const std::string reading = input_state_.FirstSegmentReading();
  // tsf-deep-integration-spec §3.6: the typed romaji spells the whole reading,
  // so the roman forms spell the first segment in Hepburn.
  const std::string surface = core::BuildCommitForm(reading, form);
  std::optional<PendingCommitObservation> observation;
  commit_readings_.clear();
  if (form != core::CommitForm::FullwidthRoman && form != core::CommitForm::HalfwidthRoman)
    commit_readings_.push_back(PlainReading(surface, reading));
  // Only the katakana forms are learned (§3.6), for the first segment.
  if (form == core::CommitForm::Katakana || form == core::CommitForm::HalfwidthKatakana) {
    const auto privacy = ResolvePrivacy(context, false);
    if (privacy.learning_allowed && batch_learning_allowed_) {
      ipc::CandidateField chosen;
      chosen.surface = surface;
      chosen.reading = reading;
      chosen.source = "heuristic";
      observation =
          PendingCommitObservation{reading, std::move(chosen), {}, {}, privacy.secure, true};
    }
  }
  // Core closes the window and asks for the remaining reading (§6.1).
  auto result = input_state_.WithLiveConversion(local_settings_.LiveConversionSnapshot())
                    .WithPunctuationConversion(local_settings_.PunctuationConversionSnapshot())
                    .HandleEvent(event);
  std::erase_if(result.actions, [](const core::ClientAction& action) {
    return !std::holds_alternative<core::QueryCandidates>(action);
  });
  return CommitFirstSegment(context, surface, std::move(result), std::move(observation));
}

HRESULT TextService::CommitFirstSegment(ITfContext* context, std::string surface,
                                        core::HandleResult result,
                                        std::optional<PendingCommitObservation> observation) {
  if (!context || surface.empty()) return S_OK;
  const std::string remaining = input_state_.RemainingReading();
  // Put back only when the edit session cannot even be created.
  const core::InputState previous_state = input_state_;
  const std::string previous_kana = preedit_kana_;
  const core::RomajiKanaConverter previous_romaji = romaji_;
  const std::string previous_marked = core_marked_surface_;
  const std::vector<TipCandidate> previous_shown = shown_candidates_;
  const int previous_selected = selected_candidate_idx_;
  const std::string previous_raw_romaji = english_raw_romaji_;

  ClearPrediction();
  candidate_ui_.EndUI();
  shown_candidates_.clear();
  selected_candidate_idx_ = 0;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    candidates_.clear();
    candidates_query_token_ = 0;
    candidate_window_show_pending_ = false;
    corrected_reading_result_.reset();
  }
  segment_query_.reset();
  CancelOutstandingQueries();
  // §6.1: from now on the composition holds the remaining reading as reading
  // input shows it. The live conversion and the typed romaji belonged to the
  // whole reading.
  live_display_reading_.clear();
  live_display_surface_.clear();
  live_display_segments_.clear();
  live_display_auto_punctuation_ = false;
  live_carries_.clear();
  english_raw_romaji_.clear();
  input_state_ = result.next;
  preedit_kana_ = input_state_.confirmed_kana();
  romaji_ = input_state_.pending_romaji();
  core_marked_surface_ = remaining;
  core_input_active_ = true;
  // commit-undo-spec §8: a partial commit records no undo target, and an
  // undo put back before it owes no "undo" (§7).
  DropCommitUndoTarget("partial_commit");
  pending_undo_correction_.reset();
  last_commit_undo_pair_.reset();
  recent_character_form_commit_.reset();
  // typo-correction-learning-spec §4-1: the tracker and the commit it held go,
  // so no ObserveTypo pairs the corrected reading with a part of the input.
  pending_typo_commit_.reset();
  typo_tracker_.Reset();
  // The composition stays, so a Backspace edits the remaining reading.
  if (observation) observation->arms_undo = false;
  pending_commit_observation_ = std::move(observation);
  // A lifecycle commit before the edit session writes the text shown whole.
  commit_surface_ = surface + remaining;
  committing_ = true;
  partial_commit_ =
      PartialCommit{std::move(surface), remaining, input_state_, std::move(result.actions)};
  SetCommitContext(context);
  const HRESULT commit_hr = RequestCommitEditSession(context);
  if (completed_partial_commit_) {
    const HRESULT finish_hr = FinishPartialCommit(context);
    return finish_hr == E_OUTOFMEMORY ? finish_hr : S_OK;
  }
  if (SUCCEEDED(commit_hr)) {
    // The edit session committed the text whole (the host had ended the
    // composition), as a lifecycle commit does.
    preedit_kana_.clear();
    romaji_.Reset();
    input_state_ = input_state_.Reset();
    core_marked_surface_.clear();
    return S_OK;
  }
  if (commit_hr == E_OUTOFMEMORY && committing_ && partial_commit_) {
    // No session was created, so the document is unchanged. The resized
    // Selecting comes back with its window, so the same key can commit again.
    // What was dropped above stays dropped, each on the safe side: no query is
    // left (the first segment's list was answered, and the Selecting shown
    // reads shown_candidates_, not candidates_), no live text or corrected
    // reading is shown, and no undo target, pending "undo", NonConvert target,
    // typo pair or prediction survives, so nothing is learned or put back from
    // this input that it would not have been after the partial commit.
    committing_ = false;
    commit_surface_.clear();
    partial_commit_.reset();
    pending_commit_observation_.reset();
    ClearCommitContext();
    input_state_ = previous_state;
    preedit_kana_ = previous_kana;
    romaji_ = previous_romaji;
    core_marked_surface_ = previous_marked;
    shown_candidates_ = previous_shown;
    selected_candidate_idx_ = previous_selected;
    english_raw_romaji_ = previous_raw_romaji;
    try {
      if (!shown_candidates_.empty())
        candidate_ui_.BeginUI(thread_mgr_, CompositionAnchorRect(),
                              BuildCandidateViews(shown_candidates_), selected_candidate_idx_);
    } catch (...) {
      // The logical state is back; the window returns with the next key.
    }
    return commit_hr;
  }
  // §6.2 (tsf-deep-integration-spec §2.4.1): a refused session leaves the
  // commit waiting for the next key, which retries it before the remaining
  // reading's query goes out.
  return S_OK;
}

HRESULT TextService::FinishPartialCommit(ITfContext* context) {
  if (!completed_partial_commit_) return S_OK;
  PartialCommit done = std::move(*completed_partial_commit_);
  completed_partial_commit_.reset();
  // §6.2: the left context of the remaining reading's query is read now, so
  // it holds the committed surface.
  core_marked_surface_ = done.remaining;
  core_input_active_ = true;
  return ApplyInputStateResult(context,
                               core::HandleResult{std::move(done.queries), std::move(done.next)});
}

// --- IPC worker (M4 + M6 + M10) ---

void TextService::StartIpcWorker() {
  AZOOKEY_ASSERT_UI_THREAD();
  retry_stop_.store(false, std::memory_order_release);
  retry_in_flight_.store(false, std::memory_order_release);
  retry_finished_.store(false, std::memory_order_release);
  candidate_ui_.SetRetryInFlight(false);
  ipc_stop_.store(false);
  // A worker stopped while Disconnected leaves no Stopped transition behind, so
  // a reactivation starts its attempt count afresh here.
  ipc_failed_connect_attempts_ = 0;
  ipc_host_unavailable_.store(false, std::memory_order_release);
  {
    // A worker stopped right after its own drop leaves the mark; this one's
    // first connect follows no drop (DEV-2084, DEV-2140).
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    ipc_reconnect_after_own_drop_ = false;
    ipc_reconnect_after_batch_drop_ = false;
  }
  {
    std::lock_guard<std::mutex> lock(health_state_mtx_);
    health_display_state_.reset();
    health_display_generation_id_.clear();
  }
  ipc_thread_ = std::thread(&TextService::IpcWorkerThread, this);
}

void TextService::StopIpcWorker() {
  AZOOKEY_ASSERT_UI_THREAD();
  retry_stop_.store(true, std::memory_order_release);
  // A stopped retry never finishes, so a deferred reload is not sent either.
  host_config_reload_pending_ = false;
  retry_control_client_.Disconnect();
  if (retry_thread_.joinable()) retry_thread_.join();
  if (!ipc_thread_.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    ipc_stop_.store(true);
  }
  ipc_cv_.notify_one();
  ipc_client_.Disconnect();
  ipc_thread_.join();
}

std::string TextService::IpcPipeName() const {
#ifdef AZOOKEY_TSF_TESTING
  if (!ipc_pipe_name_for_test_.empty()) return ipc_pipe_name_for_test_;
#endif
  return ipc::DefaultPipeName();
}

// Interruptible backoff between reconnect attempts. Returns true when the
// worker should stop (Deactivate set ipc_stop_); StopIpcWorker notifies
// ipc_cv_ so this wakes promptly instead of sleeping out the full delay.
bool TextService::WaitForReconnectOrStop(uint32_t delay_ms) {
  AZOOKEY_ASSERT_IPC_THREAD();
  std::unique_lock<std::mutex> lock(ipc_mtx_);
  ipc_cv_.wait_for(lock, std::chrono::milliseconds(delay_ms), [this] { return ipc_stop_.load(); });
  return ipc_stop_.load();
}

// Applies one event to the primary-connection state machine (spec §8.2) and
// records the transition. Only enum names and a counter are logged, never input.
void TextService::TransitionIpcConnection(IpcConnectionEvent event) {
  AZOOKEY_ASSERT_IPC_THREAD();
  const auto from = ipc_connection_state_.load(std::memory_order_relaxed);
  const auto to = NextIpcConnectionState(from, event);
  if (!to) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_connection_state_rejected",
               {{"from", SafeLogText(std::string(IpcConnectionStateName(from)))},
                {"event", SafeLogText(std::string(IpcConnectionEventName(event)))}});
    return;
  }
  // 1-based number of the connect attempt this event belongs to, so both halves
  // of one attempt are logged or skipped together.
  uint32_t attempt = ipc_failed_connect_attempts_ + 1;
  if (event == IpcConnectionEvent::ConnectFailed || event == IpcConnectionEvent::HandshakeFailed) {
    ++ipc_failed_connect_attempts_;
  } else if (event == IpcConnectionEvent::HandshakeAccepted) {
    ipc_failed_connect_attempts_ = 0;
  }
  ipc_connection_state_.store(*to, std::memory_order_release);
#ifdef AZOOKEY_TSF_TESTING
  if (ipc_state_published_hook_for_test_)
    ipc_state_published_hook_for_test_(ipc_state_published_hook_context_for_test_, *to);
#endif
  // Set once the Host has actually failed us (not merely before the first
  // connect) and cleared on Ready, so the TIP thread knows when to stop waiting
  // for Host candidates and offer local ones.
  if (*to == IpcConnectionState::Ready || event == IpcConnectionEvent::Stopped) {
    ipc_host_unavailable_.store(false, std::memory_order_release);
  } else if (*to == IpcConnectionState::Degraded || *to == IpcConnectionState::Disconnected) {
    ipc_host_unavailable_.store(true, std::memory_order_release);
    if (event != IpcConnectionEvent::Stopped)
      PublishHealthDisplayState(CandidateHealthState::DegradedSimple);
  }
  if (!ShouldLogIpcConnectionTransition(from, *to, attempt)) return;
  const bool lost_host =
      *to == IpcConnectionState::Degraded ||
      (*to == IpcConnectionState::Disconnected && event != IpcConnectionEvent::Stopped);
  RuntimeLog(
      lost_host ? azookey::logging::RuntimeLogLevel::Warn : azookey::logging::RuntimeLogLevel::Info,
      "ipc_connection_state_transition",
      {{"from", SafeLogText(std::string(IpcConnectionStateName(from)))},
       {"to", SafeLogText(std::string(IpcConnectionStateName(*to)))},
       {"transition_event", SafeLogText(std::string(IpcConnectionEventName(event)))},
       {"attempt", static_cast<uint64_t>(attempt)},
       {"process_id", static_cast<uint64_t>(GetCurrentProcessId())}});
}

void TextService::RetryModelFromUi() {
  AZOOKEY_ASSERT_UI_THREAD();
  if (retry_in_flight_.exchange(true, std::memory_order_acq_rel)) return;
  if (retry_thread_.joinable()) retry_thread_.join();
  retry_finished_.store(false, std::memory_order_release);
  candidate_ui_.SetRetryInFlight(true);
  try {
    retry_thread_ = std::thread(&TextService::RetryModelOnControlThread, this);
  } catch (...) {
    retry_in_flight_.store(false, std::memory_order_release);
    candidate_ui_.SetRetryInFlight(false);
  }
}

void TextService::RetryModelOnControlThread() {
  using namespace std::chrono;
  using namespace azookey::ipc;
  const auto finish = [this] {
    retry_control_client_.Disconnect();
    if (!retry_stop_.load(std::memory_order_acquire)) {
      RequestHostOptionRefresh();
      retry_finished_.store(true, std::memory_order_release);
      candidate_ui_.PostCandidatesReady();
    }
  };
  const auto token = ReadClientHandshakeToken();
  if (!token || retry_stop_.load(std::memory_order_acquire) ||
      !retry_control_client_.Connect(IpcPipeName(), 500)) {
    finish();
    return;
  }
  if (retry_stop_.load(std::memory_order_acquire)) {
    finish();
    return;
  }
  HandshakeRequest handshake;
  handshake.tip_version = kTipVersion;
  handshake.client_id = ipc_client_id_;
  handshake.handshake_token = *token;
  Envelope request;
  request.version = 1;
  request.request_id = 1;
  request.trace_id = "tip-model-retry-handshake";
  request.type = MessageType::Handshake;
  request.payload_json = BuildHandshakeRequest(handshake);
  if (!retry_control_client_.Send(request)) {
    finish();
    return;
  }
  auto response = retry_control_client_.ReceiveWithTimeout(3000);
  if (!response || !IsExpectedIpcResponse(*response, 1, MessageType::Handshake)) {
    finish();
    return;
  }
  const auto accepted = ParseHandshakeResponse(response->payload_json);
  if (!accepted || !accepted->accepted || retry_stop_.load(std::memory_order_acquire)) {
    finish();
    return;
  }
  request.request_id = 2;
  request.trace_id = "tip-model-retry";
  request.type = MessageType::UpdateConfig;
  request.payload_json = "{}";
  if (!retry_control_client_.Send(request)) {
    finish();
    return;
  }
  const auto deadline = steady_clock::now() + seconds(30);
  while (!retry_stop_.load(std::memory_order_acquire) && retry_control_client_.IsConnected() &&
         steady_clock::now() < deadline) {
    response = retry_control_client_.ReceiveWithTimeout(50, deadline);
    if (response && IsExpectedIpcResponse(*response, 2, MessageType::UpdateConfig)) break;
  }
  finish();
}

void TextService::PublishHealthDisplayState(CandidateHealthState state) {
  AZOOKEY_ASSERT_IPC_THREAD();
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(health_state_mtx_);
    if (health_display_state_ != state ||
        health_display_generation_id_ != ipc_host_generation_id_) {
      health_display_state_ = state;
      health_display_generation_id_ = ipc_host_generation_id_;
      changed = true;
    }
  }
  if (changed) candidate_ui_.PostCandidatesReady();
}

// Caller holds ipc_mtx_. True when the serve loop has something to send, so an
// idle Health probe must give way to it.
bool TextService::HasQueuedIpcWorkLocked() const {
  return ipc_has_request_ || ipc_reconversion_request_.has_value() ||
         ipc_transform_request_.has_value() || ipc_prediction_request_.has_value() ||
         !ipc_send_queue_.empty() || ipc_refresh_options_.load(std::memory_order_relaxed);
}

// The Host answered a request in time: it is not silent, so clear the count of
// missed deadlines and leave Degraded if it was there (spec §8.3).
void TextService::NoteHostResponded() {
  AZOOKEY_ASSERT_IPC_THREAD();
  ipc_consecutive_deadline_misses_ = 0;
  if (ipc_connection_state_.load(std::memory_order_relaxed) == IpcConnectionState::Degraded) {
    TransitionIpcConnection(IpcConnectionEvent::ResponseRestored);
    health_diagnostics_pending_ = true;
    health_diagnostics_retry_at_ = std::chrono::steady_clock::now();
  }
}

// A request's deadline passed while the pipe stayed open (connected but
// silent). Enough of these in a row move Ready to Degraded without waiting for
// the pipe to drop.
void TextService::NoteHostDeadlineMissed() {
  AZOOKEY_ASSERT_IPC_THREAD();
  ++ipc_consecutive_deadline_misses_;
  RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_host_deadline_missed",
             {{"consecutive_misses", static_cast<uint64_t>(ipc_consecutive_deadline_misses_)}});
  if (ipc_consecutive_deadline_misses_ >= ipc_deadline_miss_threshold_ &&
      ipc_connection_state_.load(std::memory_order_relaxed) == IpcConnectionState::Ready)
    TransitionIpcConnection(IpcConnectionEvent::ResponseDeadlineExceeded);
}

// One idle Health round trip on the primary connection (spec §8.3). The wait is
// bounded by ipc_health_timeout_ms_ and abandoned as soon as a query or queued
// item arrives, so the probe never holds up QueryCandidates; a reply that lands
// after that is discarded by the next receive as a stale request id.
TextService::HealthProbeResult TextService::ProbeHostHealth(
    uint64_t request_id, std::optional<ipc::HealthPayload>* payload) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace std::chrono;

  ipc::Envelope env;
  env.version = 1;
  env.request_id = request_id;
  env.trace_id = NewTraceIdNoThrow();
  env.type = ipc::MessageType::Health;
  env.payload_json = "{}";
  if (!ipc_client_.Send(env)) return HealthProbeResult::ConnectionLost;

  constexpr uint32_t kHealthPollMs = 50;
  const auto deadline = steady_clock::now() + milliseconds(ipc_health_timeout_ms_);
  while (true) {
    bool interrupted = ipc_stop_.load();
    if (!interrupted) {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      interrupted = HasQueuedIpcWorkLocked();
    }
    if (interrupted) {
      ipc_client_.FinishTraceRequest(request_id, core::EtwResult::Cancelled);
      return HealthProbeResult::Interrupted;
    }
    if (!ipc_client_.IsConnected()) return HealthProbeResult::ConnectionLost;
    const auto now = steady_clock::now();
    if (now >= deadline) break;
    const auto remaining_ms = duration_cast<milliseconds>(deadline - now).count();
    const auto wait_ms = static_cast<uint32_t>(
        std::clamp<long long>(remaining_ms, 1, static_cast<long long>(kHealthPollMs)));
    auto response = ipc_client_.ReceiveWithTimeout(wait_ms, deadline);
    if (response && IsExpectedIpcResponse(*response, request_id, ipc::MessageType::Health)) {
      auto parsed = ipc::ParseHealth(response->payload_json);
      if (!parsed) continue;
      if (payload) *payload = std::move(parsed);
      return HealthProbeResult::Answered;
    }
  }
  if (!ipc_client_.IsConnected()) return HealthProbeResult::ConnectionLost;
  ipc_client_.FinishTraceRequest(request_id, core::EtwResult::Timeout);
  return HealthProbeResult::TimedOut;
}

// QueryDiagnostics shares the primary pipe with key requests. A key or queued
// send interrupts this bounded receive; its late reply is discarded by the
// next request-id check. Only the fixed fallback_state vocabulary reaches UI.
TextService::DiagnosticsProbeResult TextService::ProbeHostDiagnostics(uint64_t request_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace std::chrono;
  ipc::Envelope request;
  request.version = 1;
  request.request_id = request_id;
  request.trace_id = "tip-health-diagnostics";
  request.type = ipc::MessageType::QueryDiagnostics;
  request.payload_json = "{}";
  if (!ipc_client_.Send(request)) return DiagnosticsProbeResult::ConnectionLost;

  const auto deadline = steady_clock::now() + milliseconds(500);
  while (!ipc_stop_.load()) {
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      if (HasQueuedIpcWorkLocked()) {
        ipc_client_.FinishTraceRequest(request_id, core::EtwResult::Cancelled);
        return DiagnosticsProbeResult::Interrupted;
      }
    }
    if (!ipc_client_.IsConnected()) return DiagnosticsProbeResult::ConnectionLost;
    const auto now = steady_clock::now();
    if (now >= deadline) break;
    const auto remaining = duration_cast<milliseconds>(deadline - now).count();
    auto response = ipc_client_.ReceiveWithTimeout(
        static_cast<uint32_t>(std::clamp<long long>(remaining, 1, 50)), deadline);
    if (!response ||
        !IsExpectedIpcResponse(*response, request_id, ipc::MessageType::QueryDiagnostics))
      continue;
    const auto diagnostics = ipc::ParseQueryDiagnostics(response->payload_json);
    if (!diagnostics) return DiagnosticsProbeResult::Failed;
    const auto& state = diagnostics->fallback_state;
    std::optional<CandidateHealthState> display_state;
    if (state == "healthy")
      display_state = CandidateHealthState::Healthy;
    else if (state == "degraded_simple")
      display_state = CandidateHealthState::DegradedSimple;
    else if (state == "degraded_model")
      display_state = CandidateHealthState::DegradedModel;
    else if (state == "safe_mode")
      display_state = CandidateHealthState::SafeMode;
    if (!display_state) return DiagnosticsProbeResult::Failed;
    // A diagnostic reply does not override M42's local-fallback condition.
    if (!IpcHostUnavailable()) PublishHealthDisplayState(*display_state);
    return DiagnosticsProbeResult::Answered;
  }
  if (!ipc_client_.IsConnected()) return DiagnosticsProbeResult::ConnectionLost;
  ipc_client_.FinishTraceRequest(request_id, core::EtwResult::Timeout);
  return DiagnosticsProbeResult::Failed;
}

bool TextService::WaitForIpcResponseOrStop(uint32_t timeout_ms, uint64_t expected_request_id,
                                           ipc::MessageType expected_type,
                                           std::optional<ipc::Envelope>* received) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace std::chrono;

  constexpr uint32_t kResponsePollMs = 50;
  const auto deadline = steady_clock::now() + milliseconds(timeout_ms);

  while (!ipc_stop_.load() && ipc_client_.IsConnected()) {
    const auto now = steady_clock::now();
    if (now >= deadline) break;

    const auto remaining_ms = duration_cast<milliseconds>(deadline - now).count();
    uint32_t wait_ms = kResponsePollMs;
    if (remaining_ms > 0 && remaining_ms < static_cast<long long>(wait_ms)) {
      wait_ms = static_cast<uint32_t>(remaining_ms);
    }

    auto response = ipc_client_.ReceiveWithTimeout(wait_ms, deadline);
    if (response) {
      if (!IsExpectedIpcResponse(*response, expected_request_id, expected_type)) {
        // A late reply to an idle Health probe that gave way to this request.
        if (response->type == ipc::MessageType::Health) continue;
        if (expected_request_id != 0 && response->request_id != expected_request_id) {
          RuntimeLog(
              azookey::logging::RuntimeLogLevel::Warn, "ipc_stale_response",
              {{"request_id", response->request_id}, {"expected_request_id", expected_request_id}});
        } else {
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_unexpected_response_type",
                     {{"request_id", response->request_id},
                      {"response_type", SafeLogText(TypeToString(response->type))},
                      {"expected_type", SafeLogText(TypeToString(expected_type))}});
        }
        continue;
      }
      if (received) *received = std::move(response);
      return true;
    }
  }

  if (steady_clock::now() >= deadline)
    ipc_client_.FinishTraceRequest(expected_request_id, core::EtwResult::Timeout);
  return false;
}

// Send the activation handshake and wait (bounded) for acceptance. The bounded
// wait prevents a host that accepts the pipe but never replies from hanging the
// reconnect loop. Returns false on send failure, timeout, or rejection.
bool TextService::PerformHandshake() {
  AZOOKEY_ASSERT_IPC_THREAD();
  constexpr uint32_t kHandshakeTimeoutMs = 3000;
  return PerformHandshake(ipc_client_, kHandshakeTimeoutMs, NewTraceIdNoThrow(),
                          /*update_host_options=*/true);
}

bool TextService::PerformHandshake(ipc::NamedPipeClient& client, uint32_t timeout_ms,
                                   const std::string& trace_id, bool update_host_options,
                                   uint64_t request_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace azookey::ipc;

  HandshakeRequest hs;
  hs.tip_version = kTipVersion;
  hs.protocol_version = kHandshakeProtocolVersion;
  hs.capabilities = {"ping",
                     "query_candidates",
                     "query_predictions",
                     "query_live_conversion",
                     "query_batch_conversion",
                     "commit_observation",
                     "observe_typo",
                     "cancel",
                     "secure_flag"};
  hs.client_id = ipc_client_id_;
  auto token = ReadClientHandshakeToken();
#ifdef AZOOKEY_TSF_TESTING
  // Without the environment override the token comes from the real per-user
  // file, so a missing token cannot be arranged from a test otherwise.
  if (handshake_token_unavailable_for_test_.load()) token.reset();
#endif
  if (!token) {
    // The reconnect loop and the cancel connection retry within a few seconds,
    // so repeating the warn each time floods the log (DEV-1658). Log the first
    // miss, then one summary per interval; the token itself is never logged.
    constexpr auto kMissingTokenSummaryInterval = std::chrono::minutes(1);
    const auto now = std::chrono::steady_clock::now();
#ifdef AZOOKEY_TSF_TESTING
    handshake_token_miss_attempts_for_test_.fetch_add(1);
#endif
    ++handshake_token_missing_count_;
    if (handshake_token_missing_count_ == 1) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_handshake_token_unavailable");
      handshake_token_missing_logged_at_ = now;
    } else if (now - handshake_token_missing_logged_at_ >= kMissingTokenSummaryInterval) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_handshake_token_unavailable",
                 {{"attempts_since_last_log",
                   static_cast<uint64_t>(handshake_token_missing_count_ -
                                         handshake_token_missing_logged_count_)}});
      handshake_token_missing_logged_at_ = now;
    } else {
      return false;
    }
    handshake_token_missing_logged_count_ = handshake_token_missing_count_;
    return false;
  }
  if (handshake_token_missing_count_ != 0) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_handshake_token_recovered",
               {{"missed_attempts", static_cast<uint64_t>(handshake_token_missing_count_)}});
    handshake_token_missing_count_ = 0;
    handshake_token_missing_logged_count_ = 0;
  }
  hs.handshake_token = *token;

  Envelope henv;
  henv.version = 1;
  henv.request_id = request_id;
  henv.trace_id = trace_id;
  henv.type = MessageType::Handshake;
  henv.payload_json = BuildHandshakeRequest(hs);

  if (!client.Send(henv)) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_handshake_send_failed");
    return false;
  }
  const auto handshake_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  // A handshake sent on an already-serving connection can meet a response the
  // query loop abandoned. Read past anything that is not this handshake's
  // reply rather than dropping the connection over it.
  std::optional<HandshakeResponse> hpayload;
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= handshake_deadline) {
      client.FinishTraceRequest(henv.request_id, core::EtwResult::Timeout);
      break;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(handshake_deadline - now).count();
    auto hres = client.ReceiveWithTimeout(static_cast<uint32_t>(remaining > 0 ? remaining : 1));
    if (!hres) {
      if (std::chrono::steady_clock::now() >= handshake_deadline)
        client.FinishTraceRequest(henv.request_id, core::EtwResult::Timeout);
      break;
    }
    if (!IsExpectedIpcResponse(*hres, henv.request_id, MessageType::Handshake)) continue;
    hpayload = ParseHandshakeResponse(hres->payload_json);
    break;
  }
  if (!hpayload || !hpayload->accepted) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_handshake_rejected");
    return false;
  }
  if (update_host_options) {
    ObserveHostGeneration(hpayload->host_generation_id);
    batch_romaji_conversion_.store(hpayload->batch_romaji_conversion, std::memory_order_relaxed);
    ipc_host_oob_cancel_ = std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                                     "oob_cancel") != hpayload->capabilities.end();
    ipc_host_live_conversion_ =
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                  "query_live_conversion") != hpayload->capabilities.end();
    ipc_host_query_predictions_ =
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                  "query_predictions") != hpayload->capabilities.end();
    ipc_host_commit_segments_.store(
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                  "commit_segments") != hpayload->capabilities.end(),
        std::memory_order_relaxed);
    ipc_host_english_candidates_.store(
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                  "english_candidates") != hpayload->capabilities.end(),
        std::memory_order_relaxed);
    ipc_host_mixed_english_.store(
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(), "mixed_english") !=
            hpayload->capabilities.end(),
        std::memory_order_relaxed);
    ipc_host_raw_keys_.store(std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                                       "raw_keys") != hpayload->capabilities.end(),
                             std::memory_order_relaxed);
    ipc_host_app_profile_.store(
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(), "app_profile") !=
            hpayload->capabilities.end(),
        std::memory_order_relaxed);
    ipc_host_commit_correction_.store(
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                  "commit_correction") != hpayload->capabilities.end(),
        std::memory_order_relaxed);
    ipc_host_transform_selected_text_.store(
        std::find(hpayload->capabilities.begin(), hpayload->capabilities.end(),
                  "transform_selected_text") != hpayload->capabilities.end(),
        std::memory_order_relaxed);
    batch_romaji_preview_romaji_.store(hpayload->batch_romaji_preview_style == "romaji",
                                       std::memory_order_relaxed);
    batch_conversion_ai_cleanup_.store(hpayload->batch_conversion_mode == "ai-cleanup",
                                       std::memory_order_relaxed);
    batch_auto_punctuation_.store(hpayload->batch_auto_punctuation, std::memory_order_relaxed);
    number_rewriter_.store(hpayload->number_rewriter, std::memory_order_relaxed);
    katakana_rewriter_.store(hpayload->katakana_rewriter, std::memory_order_relaxed);
    date_time_rewriter_.store(hpayload->date_time_rewriter, std::memory_order_relaxed);
    calculator_rewriter_.store(hpayload->calculator_rewriter, std::memory_order_relaxed);
    symbol_rewriter_.store(hpayload->symbol_rewriter, std::memory_order_relaxed);
    emoji_rewriter_.store(hpayload->emoji_rewriter, std::memory_order_relaxed);
    emoji_trigger_search_.store(hpayload->emoji_trigger_search, std::memory_order_relaxed);
    emoji_max_candidates_.store(hpayload->emoji_max_candidates, std::memory_order_relaxed);
    emoji_trigger_min_query_length_.store(hpayload->emoji_trigger_min_query_length,
                                          std::memory_order_relaxed);
    max_candidates_.store(hpayload->max_candidates, std::memory_order_relaxed);
    // The option flags show which batch mode this TIP serves keys with, so a
    // per-key query under batchRomajiConversion can be traced to a stale
    // handshake (DEV-1493). Booleans only: no input, token or path. The key
    // avoids "candidate", which the logger redacts as possible body text.
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_connected",
               {{"host_version", SafeLogText(hpayload->host_version)},
                {"host_generation_id", SafeLogText(hpayload->host_generation_id)},
                {"batch_romaji_conversion", hpayload->batch_romaji_conversion},
                {"batch_conversion_ai_cleanup", hpayload->batch_conversion_mode == "ai-cleanup"},
                {"english_supported", ipc_host_english_candidates_.load()}});
    health_diagnostics_pending_ = true;
    health_diagnostics_retry_at_ = std::chrono::steady_clock::now();
    health_probe_before_diagnostics_retry_ = false;
    last_health_response_.reset();
  }
  return true;
}

bool TextService::ObserveHostGeneration(const std::string& host_generation_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  std::string previous_generation_id;
  bool first_observation = false;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    if (!ipc_has_known_host_generation_) {
      if (host_generation_id.empty()) return false;
      ipc_has_known_host_generation_ = true;
      ipc_host_generation_id_ = host_generation_id;
      first_observation = true;
    } else if (ipc_host_generation_id_ != host_generation_id) {
      previous_generation_id = ipc_host_generation_id_;
      ipc_host_generation_id_ = host_generation_id;
      // A pending reading remains valid for the replacement Host. Give it a
      // new request id so any response from the previous generation is stale,
      // but keep ipc_has_request_ set so the reading is reissued after the
      // handshake completes.
      ++ipc_pending_id_;
      ipc_inflight_id_ = 0;
      ipc_inflight_trace_id_.clear();
      changed = true;
    }
  }

  if (first_observation) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_host_generation_observed",
               {{"host_generation_id", SafeLogText(host_generation_id)}});
  }
  if (!changed) return false;

  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    candidates_.clear();
  }
  RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_host_generation_changed",
             {{"previous_host_generation_id", SafeLogText(previous_generation_id)},
              {"host_generation_id", SafeLogText(host_generation_id)}});
  return true;
}

// Called on the local settings watcher thread. Only flags the worker: the
// handshake itself must run on the IPC thread that owns the connection.
void TextService::RequestHostOptionRefresh() {
  ipc_refresh_options_.store(true, std::memory_order_relaxed);
  {
    // Taken and released only to order the store against the worker's
    // predicate check, which runs under this mutex. Without it the flag can
    // land between that check and the wait, and the wake-up is lost.
    std::lock_guard<std::mutex> lock(ipc_mtx_);
  }
  ipc_cv_.notify_all();
}

bool TextService::SendCancelOutOfBand(uint64_t target_request_id, const std::string& trace_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  return SendCancelOutOfBand(target_request_id, kCancelConnectTimeoutMs, kCancelHandshakeTimeoutMs,
                             trace_id);
}

bool TextService::SendCancelOutOfBand(uint64_t target_request_id, uint32_t connect_timeout_ms,
                                      uint32_t handshake_timeout_ms, const std::string& trace_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace azookey::ipc;

  // Local cancellation is final even when the best-effort OOB delivery fails.
  ipc_client_.FinishTraceRequest(target_request_id, core::EtwResult::Cancelled);
  const auto pipe_name = IpcPipeName();
  if (pipe_name.empty()) return false;

  NamedPipeClient cancel_client;
  cancel_client.SetTraceClientId(TraceGuid(ipc_client_id_));
  if (!cancel_client.Connect(pipe_name, connect_timeout_ms)) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_cancel_connect_failed",
               {{"target_request_id", target_request_id}});
    return false;
  }
  if (!PerformHandshake(cancel_client, handshake_timeout_ms, NewTraceIdNoThrow(),
                        /*update_host_options=*/false)) {
    return false;
  }

  Envelope cancel_env;
  cancel_env.version = 1;
  cancel_env.request_id = 2;
  cancel_env.trace_id = trace_id;
  cancel_env.type = MessageType::Cancel;
  cancel_env.payload_json = BuildCancel({target_request_id});
  if (!cancel_client.Send(cancel_env)) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_cancel_send_failed",
               {{"target_request_id", target_request_id}});
    return false;
  }
  return true;
}

// Re-arm a QueryCandidates that was pulled from the queue but not delivered
// because the pipe dropped, so the reconnected serve loop re-issues it without
// the user retyping. Skipped when a newer request or a commit already
// superseded it (ipc_pending_id_ has moved on).
void TextService::RearmPendingQuery(uint64_t req_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  if (ipc_pending_id_ == req_id) ipc_has_request_ = true;
}

void TextService::IpcWorkerThread() {
  // A scoped observer only: /EHsc cannot safely recover from an asynchronous
  // fault across the worker's C++ locks/RAII. Preserve application/OS handling.
  // Keep the numeric code available to a debugger without logging on this path.
  static_assert(std::atomic<uint32_t>::is_always_lock_free);
  __try {
    IpcWorkerThreadImpl();
  } __except ((ipc_worker_exception_code_.store(GetExceptionCode(), std::memory_order_relaxed),
               EXCEPTION_CONTINUE_SEARCH)) {
  }
}

void TextService::IpcWorkerThreadImpl() {
  AZOOKEY_BIND_IPC_THREAD();
  using namespace azookey::ipc;

  const auto pipe_name = IpcPipeName();
  if (pipe_name.empty()) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Error, "ipc_pipe_name_unavailable",
               {{"error_code", SafeLogText("transport")}});
    return;
  }
  // Reconnect with jittered exponential backoff so the worker survives a host
  // that is started after the TIP, crashes, or restarts, without every TIP in
  // the session retrying in lockstep. The thread exits only on Deactivate
  // (ipc_stop_), never on a dropped connection (DEV-168).
  constexpr uint32_t kConnectTimeoutMs = 500;
  constexpr uint32_t kBackoffMinMs = 250;
  constexpr uint32_t kBackoffMaxMs = 3000;
  IpcReconnectBackoff backoff(kBackoffMinMs, kBackoffMaxMs);

  while (!ipc_stop_.load()) {
    // Cleared before connecting: this handshake already carries whatever the
    // settings file holds now, while a change that lands afterwards keeps the
    // flag set and is picked up by ServeConnection.
    ipc_refresh_options_.store(false, std::memory_order_relaxed);
    TransitionIpcConnection(IpcConnectionEvent::ConnectStarted);
    bool established = false;
    if (!ipc_client_.Connect(pipe_name, kConnectTimeoutMs)) {
      TransitionIpcConnection(IpcConnectionEvent::ConnectFailed);
    } else {
      TransitionIpcConnection(IpcConnectionEvent::PipeConnected);
      // PerformHandshake applies a Host generation change (stale request IDs)
      // before Ready is entered, as spec §8.2 requires.
      established = PerformHandshake();
      if (established) ipc_consecutive_deadline_misses_ = 0;
      TransitionIpcConnection(established ? IpcConnectionEvent::HandshakeAccepted
                                          : IpcConnectionEvent::HandshakeFailed);
    }
    if (!established) {
      ipc_client_.Disconnect();
      FinishReconnectAttempt(false);
      if (WaitForReconnectOrStop(backoff.Next())) break;
      continue;
    }
    FinishReconnectAttempt(true);

    // Healthy connection: reset backoff and serve until the pipe drops. A
    // QueryCandidates enqueued while the host was down is still pending and is
    // picked up immediately, so candidates recover without the user retyping.
    backoff.Reset();
    ServeConnection();

    ipc_client_.Disconnect();
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      ipc_inflight_id_ = 0;
      ipc_inflight_trace_id_.clear();
    }
    if (!ipc_stop_.load()) TransitionIpcConnection(IpcConnectionEvent::ConnectionLost);
  }

  if (ipc_connection_state_.load(std::memory_order_relaxed) != IpcConnectionState::Disconnected)
    TransitionIpcConnection(IpcConnectionEvent::Stopped);
  RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_worker_stopped");
}

// Serve QueryCandidates / fire-and-forget traffic over an already-handshaken
// connection. Returns when the pipe drops (so the caller reconnects) or when
// Deactivate sets ipc_stop_. Cancel can use a short-lived control connection so
// an in-flight query on the primary pipe can be interrupted before it replies.
void TextService::ServeConnection() {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace azookey::ipc;

  // A new connection may be a new Host whose dictionaries or learning differ.
  live_prefetch_ = {};

  uint64_t next_id = 2;

  while (true) {
    std::string reading;
    std::string left_context;
    std::string raw_romaji;
    std::vector<std::string> alt_readings;
    std::string raw_keys;
    std::optional<AppIdentity> app;
    std::string remaining_reading;
    std::shared_ptr<const core::CustomRomajiTable> batch_table;
    bool english_candidates = false;
    bool mixed_english = false;
    std::string batch_mode;
    std::string trace_id;
    std::chrono::steady_clock::time_point trace_start;
    uint64_t req_id = 0;
    uint64_t query_token = 0;
    uint64_t exposure_generation = 0;
    bool has_qc = false;
    bool is_batch = false;
    bool is_live_conversion = false;
    bool apply_live_preview = false;
    bool auto_punctuation = false;
    std::string punctuation_style;
    bool live = true;
    bool secure = true;
    bool learning_allowed = false;
    bool detailed_logging_allowed = false;
    std::string emoji_trigger;
    std::vector<IpcSendItem> to_send;
    std::optional<ReconversionRequest> reconversion;
    std::optional<TransformRequest> transform;
    bool health_due = false;
    bool diagnostics_due = false;

    {
      std::unique_lock<std::mutex> lock(ipc_mtx_);
      const auto now = std::chrono::steady_clock::now();
      if (health_diagnostics_pending_ && !health_probe_before_diagnostics_retry_ &&
          now >= health_diagnostics_retry_at_ && !HasQueuedIpcWorkLocked()) {
        diagnostics_due = true;
      } else {
        auto wait = std::chrono::milliseconds(ipc_health_interval_ms_);
        if (health_diagnostics_pending_ && health_diagnostics_retry_at_ > now)
          wait = std::min(wait, std::chrono::duration_cast<std::chrono::milliseconds>(
                                    health_diagnostics_retry_at_ - now) +
                                    std::chrono::milliseconds(1));
        const bool idle = !ipc_cv_.wait_for(
            lock, wait, [this] { return ipc_stop_.load() || HasQueuedIpcWorkLocked(); });
        if (idle) {
          diagnostics_due = health_diagnostics_pending_ &&
                            !health_probe_before_diagnostics_retry_ &&
                            std::chrono::steady_clock::now() >= health_diagnostics_retry_at_;
          health_due = !diagnostics_due;
        }
      }
      if (ipc_stop_.load()) break;

      to_send = std::move(ipc_send_queue_);
      ipc_send_queue_.clear();
      reconversion = std::move(ipc_reconversion_request_);
      ipc_reconversion_request_.reset();

      if (ipc_has_request_) {
        reading = ipc_pending_reading_;
        left_context = ipc_pending_left_context_;
        raw_romaji = ipc_pending_raw_romaji_;
        alt_readings = ipc_pending_alt_readings_;
        raw_keys = ipc_pending_raw_keys_;
        app = ipc_pending_app_;
        remaining_reading = ipc_pending_remaining_reading_;
        batch_table = ipc_pending_batch_table_;
        english_candidates = ipc_pending_english_candidates_;
        mixed_english = ipc_pending_mixed_english_;
        batch_mode = ipc_pending_batch_mode_;
        trace_id = ipc_pending_trace_id_;
        trace_start = ipc_pending_trace_start_;
        req_id = ipc_pending_id_;
        query_token = ipc_pending_query_token_;
        exposure_generation = ipc_pending_exposure_generation_;
        is_batch = ipc_pending_is_batch_;
        is_live_conversion = ipc_pending_is_live_conversion_;
        apply_live_preview = ipc_pending_apply_live_preview_;
        auto_punctuation = ipc_pending_auto_punctuation_;
        punctuation_style = ipc_pending_punctuation_style_;
        live = ipc_pending_live_;
        secure = ipc_pending_secure_;
        learning_allowed = ipc_pending_learning_allowed_;
        detailed_logging_allowed = ipc_pending_detailed_logging_allowed_;
        emoji_trigger = ipc_pending_emoji_trigger_;
        ipc_has_request_ = false;
        has_qc = true;
      }
    }

    if (diagnostics_due) {
      const auto result = ProbeHostDiagnostics(next_id++);
      if (result == DiagnosticsProbeResult::ConnectionLost) return;
      if (result == DiagnosticsProbeResult::Answered) {
        health_diagnostics_pending_ = false;
        health_probe_before_diagnostics_retry_ = false;
      } else {
        // An interrupted or malformed/timed-out reply leaves the last display
        // in place. Retry once the primary pipe has been idle for an interval.
        health_diagnostics_retry_at_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(ipc_health_interval_ms_);
        health_probe_before_diagnostics_retry_ = true;
      }
      continue;
    }

    // Nothing to send for a whole interval: probe the Host so a connected but
    // silent Host is noticed without waiting for the next keystroke.
    if (health_due) {
      std::optional<HealthPayload> health;
      switch (ProbeHostHealth(next_id++, &health)) {
        case HealthProbeResult::Answered:
          health_probe_before_diagnostics_retry_ = false;
          NoteHostResponded();
          if (health) {
            const auto observation = std::make_pair(health->status, health->model_loaded);
            if (!last_health_response_ || *last_health_response_ != observation) {
              health_diagnostics_pending_ = true;
              health_diagnostics_retry_at_ = std::chrono::steady_clock::now();
            }
            last_health_response_ = observation;
          }
          break;
        case HealthProbeResult::TimedOut:
          health_probe_before_diagnostics_retry_ = false;
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_health_timeout");
          NoteHostDeadlineMissed();
          break;
        case HealthProbeResult::Interrupted:
          break;
        case HealthProbeResult::ConnectionLost:
          if (!ipc_stop_.load())
            RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_health_send_failed");
          return;
      }
      continue;
    }

    // The settings file changed under a connection that never drops, so the
    // batch mode, punctuation policy and rewriter flags this TIP received at
    // activation are stale. Re-run the handshake before serving anything with
    // them; a refusal drops to the reconnect loop, which handshakes again. The
    // queue this iteration already took ownership of goes back first, so a
    // refused refresh cannot swallow a CommitObservation.
    if (ipc_refresh_options_.exchange(false, std::memory_order_relaxed)) {
      constexpr uint32_t kRefreshHandshakeTimeoutMs = 3000;
      if (!PerformHandshake(ipc_client_, kRefreshHandshakeTimeoutMs, NewTraceIdNoThrow(),
                            /*update_host_options=*/true, next_id++)) {
        RequeueUnackedSendItems(to_send, 0);
        if (reconversion) {
          std::lock_guard<std::mutex> lock(ipc_mtx_);
          if (!ipc_reconversion_request_) ipc_reconversion_request_ = std::move(reconversion);
        }
        if (has_qc) RearmPendingQuery(req_id);
        return;
      }
      NoteHostResponded();
      // Separates a settings refresh from the activation handshake in the
      // log; the ipc_connected record just before it carries the new flags.
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_host_options_refreshed",
                 {{"batch_romaji_conversion", batch_romaji_conversion_.load()}});
    }

    // Drain fire-and-forget queue (CommitObservation, Cancel) first. A send or
    // response failure here means the pipe dropped (e.g. the host restarted):
    // requeue the ACK-awaiting items this iteration did not confirm, re-arm any
    // query pulled this iteration and return so the outer loop reconnects,
    // instead of looping back to the wait on a dead connection.
    for (size_t i = 0; i < to_send.size(); ++i) {
      auto& item = to_send[i];
      if (!CanSendQueuedItem(item)) continue;
      Envelope env;
      env.version = 1;
      env.request_id = next_id++;
      env.trace_id = item.trace_id;
      env.type = item.type;
      env.payload_json = item.payload_json;
      bool sent_out_of_band = false;
      if (item.type == MessageType::Cancel && item.cancel_target_id != 0) {
        sent_out_of_band = SendCancelOutOfBand(item.cancel_target_id, item.trace_id);
        if (!sent_out_of_band) {
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_cancel_fallback",
                     {{"target_request_id", item.cancel_target_id}});
        }
      }
      if (!sent_out_of_band && !ipc_client_.Send(env)) {
        if (!ipc_stop_.load()) {
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_queue_send_failed",
                     {{"message_type", SafeLogText(TypeToString(item.type))}});
          RequeueUnackedSendItems(to_send, i);
        }
        if (has_qc) RearmPendingQuery(req_id);
        if (reconversion) {
          std::lock_guard<std::mutex> lock(ipc_mtx_);
          if (!ipc_reconversion_request_) ipc_reconversion_request_ = std::move(reconversion);
        }
        return;
      }
      if (!sent_out_of_band && item.expects_response) {
        constexpr uint32_t kFafResponseTimeoutMs = 3000;
        if (!WaitForIpcResponseOrStop(kFafResponseTimeoutMs, env.request_id, item.type)) {
          if (ipc_stop_.load()) return;
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_queue_receive_failed",
                     {{"message_type", SafeLogText(TypeToString(item.type))}});
          // The host may or may not have applied this item before the pipe
          // dropped, so the resend is at-least-once; observation_id lets the
          // host discard the duplicate (DEV-554).
          RequeueUnackedSendItems(to_send, i);
          if (has_qc) RearmPendingQuery(req_id);
          if (reconversion) {
            std::lock_guard<std::mutex> lock(ipc_mtx_);
            if (!ipc_reconversion_request_) ipc_reconversion_request_ = std::move(reconversion);
          }
          return;
        }
      }
    }

    if (reconversion && !ConvertReconversion(*reconversion, next_id)) {
      if (has_qc) RearmPendingQuery(req_id);
      return;
    }
    // Taken only now, so the early returns above never lose the prompt
    // window's request (M16, ai-backend-spec section 4.1).
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      transform = std::move(ipc_transform_request_);
      ipc_transform_request_.reset();
    }
    if (transform && !SendTransformSelectedText(*transform, next_id)) {
      if (has_qc) RearmPendingQuery(req_id);
      return;
    }

    if (!has_qc || (reading.empty() && emoji_trigger.empty())) {
      QueryPendingPrediction(next_id);
      continue;
    }
    if (is_batch) {
      ConvertBatch(req_id, reading, raw_romaji, batch_mode, trace_id, english_candidates, secure,
                   std::move(batch_table));
      if (!ipc_client_.IsConnected()) return;
      continue;
    }

    if (is_live_conversion && !ipc_host_live_conversion_) {
      // A protocol-v1 Host from before M14 cannot parse the new type. Keep
      // live preedit through its supported candidate response instead.
      is_live_conversion = false;
      apply_live_preview = true;
    }

    Envelope qenv;
    qenv.version = 1;
    qenv.request_id = req_id;
    {
      ScopedTracePhase phase(trace_id, logging::Phase::IpcSerialize);
      qenv.trace_id = trace_id;
      if (is_live_conversion) {
        qenv.type = MessageType::QueryLiveConversion;
        QueryLiveConversionRequest lreq{reading, left_context, auto_punctuation, punctuation_style};
        // M63 sections 9.1 and 9.4; a secure field sends no live request.
        lreq.secure = secure;
        if (mixed_english && !secure) {
          lreq.raw_romaji = raw_romaji;
          lreq.mixed_english = true;
        }
        qenv.payload_json = BuildQueryLiveConversionRequest(lreq);
      } else {
        QueryCandidatesRequest qreq;
        qreq.reading = reading;
        qreq.left_context = secure ? std::string{} : left_context;
        qreq.max_candidates = max_candidates_.load(std::memory_order_relaxed);
        qreq.live = live;
        qreq.secure = secure;
        qreq.learning_allowed = learning_allowed;
        qreq.emoji_trigger = emoji_trigger;
        if (english_candidates && !secure) {
          qreq.raw_romaji = raw_romaji;
          qreq.english_candidates = true;
          qreq.mixed_english = mixed_english;
        }
        if (!emoji_trigger.empty()) {
          qreq.max_candidates = emoji_max_candidates_.load(std::memory_order_relaxed);
        }
        qreq.alt_readings = alt_readings;
        // M55 section 12.13: only to a Host that advertised "raw_keys" in this
        // connection's handshake, and never for a secure field.
        if (!secure && ipc_host_raw_keys_.load(std::memory_order_relaxed)) qreq.raw_keys = raw_keys;
        // app-profile-spec §3.1: likewise only to a Host that reads it.
        if (ipc_host_app_profile_.load(std::memory_order_relaxed)) qreq.app = app;
        // Segment-editing-spec §5.1: the first segment's query; a Host that
        // does not know the field reads it as an ordinary one.
        qreq.remaining_reading = remaining_reading;
        qenv.type = MessageType::QueryCandidates;
        qenv.payload_json = BuildQueryCandidatesRequest(qreq);
      }
    }

    const bool window_query = !live && !is_batch && !is_live_conversion;
    // Mark the request as in-flight so CommitSelected can cancel it even
    // after ipc_has_request_ has been cleared by this thread.
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      ipc_inflight_id_ = req_id;
      ipc_inflight_trace_id_ = trace_id;
      ipc_inflight_window_query_id_ = window_query ? req_id : 0;
    }

    const auto query_sent_at = std::chrono::steady_clock::now();
    if (!ipc_client_.Send(qenv)) {
      {
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        ipc_inflight_id_ = 0;
        ipc_inflight_trace_id_.clear();
        ipc_inflight_window_query_id_ = 0;
      }
      // Pipe died after we cleared ipc_has_request_: re-arm so the reconnected
      // loop re-issues this reading without the user retyping.
      RearmPendingQuery(req_id);
      if (!ipc_stop_.load())
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_query_send_failed",
                   {{"request_id", req_id}});
      break;
    }

    // If a Cancel targeting our just-sent QC arrives, the host returns no
    // response (Dispatcher::HandleQueryCandidates returns std::nullopt for
    // canceled requests).  Track that so we abandon the receive instead of
    // spinning until the pipe disconnects.
    bool cancel_inflight = false;
    bool cancel_inflight_out_of_band = false;

    // Drain fire-and-forget items (Cancel) that were enqueued while we were
    // preparing/sending this query.  Only items that do NOT expect a response
    // are sent here — response-awaiting items (CommitObservation) stay in the
    // queue for the next loop iteration so their response isn't confused with
    // the pending QueryCandidates response.  Sending cancels here rather than
    // after Receive() means they reach the host pipeline as soon as possible.
    {
      std::vector<IpcSendItem> faf_now;
      {
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        std::vector<IpcSendItem> deferred;
        for (auto& item : ipc_send_queue_) {
          if (!item.expects_response)
            faf_now.push_back(std::move(item));
          else
            deferred.push_back(std::move(item));
        }
        ipc_send_queue_ = std::move(deferred);
      }
      for (auto& item : faf_now) {
        if (!CanSendQueuedItem(item)) continue;
        Envelope env;
        env.version = 1;
        env.request_id = next_id++;
        env.trace_id = item.trace_id;
        env.type = item.type;
        env.payload_json = item.payload_json;
        bool sent_out_of_band = false;
        if (item.type == MessageType::Cancel && item.cancel_target_id != 0) {
          sent_out_of_band = SendCancelOutOfBand(item.cancel_target_id, item.trace_id);
          if (!sent_out_of_band) {
            RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_post_query_cancel_fallback",
                       {{"target_request_id", item.cancel_target_id}});
          }
        }
        if (!sent_out_of_band && !ipc_client_.Send(env))
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_post_query_cancel_send_failed",
                     {{"message_type", SafeLogText(TypeToString(item.type))}});
        if (item.type == MessageType::Cancel && item.cancel_target_id == req_id) {
          cancel_inflight = true;
          cancel_inflight_out_of_band = sent_out_of_band;
        }
      }
    }

    // Poll in 50ms slices so cancels enqueued while the host processes the
    // query can be forwarded without waiting for the full response. Normal
    // live QueryCandidates has a request-level deadline; batch conversion can
    // legitimately take longer and keeps the existing unbounded wait. A test
    // may set the deadline to 0 (none) and end the wait with
    // expire_query_deadline_for_test instead (DEV-1830).
    const uint32_t query_deadline_ms =
        window_query ? window_query_deadline_ms_ : query_deadline_ms_;
    const std::optional<std::chrono::steady_clock::time_point> query_request_deadline =
        is_batch || query_deadline_ms == 0
            ? std::nullopt
            : std::optional<std::chrono::steady_clock::time_point>(
                  std::chrono::steady_clock::now() + std::chrono::milliseconds(query_deadline_ms));
    bool query_deadline_exceeded = false;
    bool query_deadline_expired_for_test = false;
    std::optional<ipc::Envelope> qres;
    while (!cancel_inflight_out_of_band && !ipc_stop_.load() && ipc_client_.IsConnected()) {
      uint32_t wait_ms = 50;
      if (!is_batch) {
        const auto now = std::chrono::steady_clock::now();
        if (query_deadline_expire_for_test_.load()) {
          query_deadline_expired_for_test = true;
          query_deadline_exceeded = true;
          break;
        }
        if (query_request_deadline) {
          if (now >= *query_request_deadline) {
            query_deadline_exceeded = true;
            break;
          }
          const auto remaining_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(*query_request_deadline - now)
                  .count();
          if (remaining_ms > 0 && remaining_ms < static_cast<long long>(wait_ms)) {
            wait_ms = static_cast<uint32_t>(remaining_ms);
          }
          if (wait_ms == 0) wait_ms = 1;
        }
      }

      qres = ipc_client_.ReceiveWithTimeout(wait_ms, query_request_deadline);
      if (qres) {
        if (!IsExpectedIpcResponse(*qres, req_id, qenv.type) || qres->trace_id != trace_id) {
          if (qres->type == ipc::MessageType::Health) {
            // A late reply to an idle Health probe that gave way to this query.
            qres.reset();
            continue;
          }
          if (qres->request_id != req_id) {
            RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_stale_response",
                       {{"request_id", qres->request_id}, {"expected_request_id", req_id}});
          } else {
            RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_unexpected_response_type",
                       {{"request_id", qres->request_id},
                        {"response_type", SafeLogText(TypeToString(qres->type))},
                        {"expected_type", SafeLogText(TypeToString(qenv.type))}});
          }
          qres.reset();
          continue;
        }
        break;
      }
      // Drain fire-and-forget items (Cancel) that arrived while we waited.
      std::vector<IpcSendItem> mid_faf;
      {
        std::lock_guard<std::mutex> lk(ipc_mtx_);
        std::vector<IpcSendItem> deferred;
        for (auto& item : ipc_send_queue_) {
          if (!item.expects_response)
            mid_faf.push_back(std::move(item));
          else
            deferred.push_back(std::move(item));
        }
        ipc_send_queue_ = std::move(deferred);
      }
      for (auto& item : mid_faf) {
        if (!CanSendQueuedItem(item)) continue;
        ipc::Envelope env;
        env.version = 1;
        env.request_id = next_id++;
        env.trace_id = item.trace_id;
        env.type = item.type;
        env.payload_json = item.payload_json;
        bool sent_out_of_band = false;
        if (item.type == ipc::MessageType::Cancel && item.cancel_target_id != 0) {
          sent_out_of_band = SendCancelOutOfBand(item.cancel_target_id, item.trace_id);
          if (!sent_out_of_band) {
            RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_mid_receive_cancel_fallback",
                       {{"target_request_id", item.cancel_target_id}});
          }
        }
        if (!sent_out_of_band && !ipc_client_.Send(env))
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_mid_receive_cancel_send_failed",
                     {{"message_type", SafeLogText(ipc::TypeToString(item.type))}});
        if (item.type == ipc::MessageType::Cancel && item.cancel_target_id == req_id) {
          cancel_inflight = true;
          cancel_inflight_out_of_band = sent_out_of_band;
        }
      }
      if (cancel_inflight_out_of_band) break;
    }
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      ipc_inflight_id_ = 0;
      ipc_inflight_trace_id_.clear();
      ipc_inflight_window_query_id_ = 0;
    }
    if (qres) {
      NoteHostResponded();
    } else if (query_deadline_exceeded && !is_batch && !(window_query && cancel_inflight)) {
      // A window query the TIP itself cancelled is not the Host's miss, even
      // when the Cancel went in band and the wait ran on (DEV-1665).
      NoteHostDeadlineMissed();
    }
    if (query_deadline_expired_for_test) query_deadline_expire_for_test_.store(false);
    std::vector<CandidateField> response_candidates;
    std::shared_ptr<const CandidateExposureOrigin> exposure_origin;
    if (cancel_inflight && cancel_inflight_out_of_band && !qres) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_query_cancelled_out_of_band",
                 {{"request_id", req_id}, {"result", SafeLogText("cancelled")}});
      ++next_id;
      continue;
    }
    if (!qres && query_deadline_exceeded && !is_batch) {
      ipc_client_.FinishTraceRequest(req_id, core::EtwResult::Timeout);
      ipc::Envelope cancel_env;
      cancel_env.version = 1;
      cancel_env.request_id = next_id++;
      cancel_env.trace_id = trace_id;
      cancel_env.type = ipc::MessageType::Cancel;
      cancel_env.payload_json = ipc::BuildCancel({req_id});
      const bool sent_out_of_band = SendCancelOutOfBand(req_id, kTimeoutCancelConnectTimeoutMs,
                                                        kTimeoutCancelHandshakeTimeoutMs, trace_id);
      if (!sent_out_of_band && !ipc_client_.Send(cancel_env)) {
        RearmPendingQuery(req_id);
        if (!ipc_stop_.load())
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
                     "ipc_query_timeout_cancel_send_failed", {{"request_id", req_id}});
        break;
      } else if (!sent_out_of_band) {
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_query_timeout_cancel_fallback",
                   {{"request_id", req_id}});
      }

      // A late window query (live = false) puts the per-key live answer made
      // with the same reading and context ahead of the TIP-local kana (DEV-1653).
      // The first segment's query takes the local candidates of its reading
      // alone (segment-editing-spec §5.2).
      if (emoji_trigger.empty()) {
        if (!live && !secure && remaining_reading.empty() && live_prefetch_.reading == reading &&
            live_prefetch_.left_context == left_context &&
            live_prefetch_.learning_allowed == learning_allowed)
          response_candidates = live_prefetch_.candidates;
        for (auto& local : BuildLocalFallbackCandidates(reading)) {
          const bool shown = std::any_of(
              response_candidates.begin(), response_candidates.end(),
              [&](const CandidateField& candidate) { return candidate.surface == local.surface; });
          if (!shown) response_candidates.push_back(std::move(local));
        }
      }
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_query_timeout",
                 {{"request_id", req_id}, {"result", SafeLogText("cancelled")}});
    } else if (!qres) {
      // Host died after the query was sent: re-arm so the reconnected loop
      // re-issues it (recover without retyping).
      RearmPendingQuery(req_id);
      if (!ipc_stop_.load())
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_query_receive_failed",
                   {{"request_id", req_id}});
      break;
    }

    if (cancel_inflight) {
      // If cancel fell back to the main pipe, the host can still return this
      // query response before seeing Cancel. Consume and discard here to keep
      // stream framing aligned for subsequent receives.
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_cancelled_reply_discarded",
                 {{"request_id", req_id}, {"result", SafeLogText("cancelled")}});
      if (qres)
        RecordDebugIpc({req_id,
                        is_live_conversion ? "QueryLiveConversion" : "QueryCandidates",
                        reading,
                        {},
                        ElapsedMs(query_sent_at),
                        true},
                       secure, detailed_logging_allowed);
      ++next_id;
      continue;
    }

    if (is_live_conversion) {
      if (qres) {
        const auto payload = ParseQueryLiveConversionResponse(qres->payload_json);
        if (payload) {
          bool notify_ui = false;
          {
            std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
            if (IsFreshQueryResult(ipc_has_request_, ipc_pending_id_, req_id) &&
                ipc_pending_trace_id_ == trace_id) {
              LiveConversionResult live_result{req_id, reading, payload->surface, trace_id,
                                               trace_start};
              // The surface the preedit shows becomes the window fallback, so a
              // late window query keeps it instead of reverting to kana. A
              // surface with inserted punctuation is not a candidate.
              if (!secure && payload->segments.empty() && !payload->surface.empty())
                live_prefetch_ = {reading,
                                  left_context,
                                  learning_allowed,
                                  {{payload->surface, reading, 1.0, "live"}}};
              live_result.segments = std::move(payload->segments);
              live_result.auto_punctuation = auto_punctuation;
              live_conversion_result_ = std::move(live_result);
              notify_ui = true;
            }
          }
          RecordDebugIpc({req_id,
                          "QueryLiveConversion",
                          reading,
                          {payload->surface},
                          ElapsedMs(query_sent_at),
                          !notify_ui},
                         secure, detailed_logging_allowed);
          if (notify_ui) candidate_ui_.PostCandidatesReady();
        }
      }
      ++next_id;
      continue;
    }

    std::string corrected_reading;
    std::string ambiguous_choice;
    std::optional<std::vector<CandidateField>> prefetch_candidates;
    if (qres) {
      auto qpayload = ParseQueryCandidatesResponse(qres->payload_json);
      if (!qpayload) {
        // Like an empty answer: a fresh window query ends its wait, or the
        // next Space would find it still pending and send nothing (DEV-1660).
        bool end_wait = false;
        {
          std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
          if (window_query && IsFreshQueryResult(ipc_has_request_, ipc_pending_id_, req_id)) {
            candidate_window_show_pending_ = false;
            // An empty answer of this request (segment-editing-spec §5.2).
            candidates_query_token_ = query_token;
            end_wait = true;
          }
        }
        // The UI thread ends the wait there and runs the keys held for it (DEV-1813).
        if (end_wait) candidate_ui_.PostCandidatesReady();
        ++next_id;
        continue;
      }
      response_candidates = std::move(qpayload->candidates);
      if (qpayload->exposure_id && !secure && learning_allowed && remaining_reading.empty() &&
          emoji_trigger.empty() &&
          exposure_generation == exposure_generation_.load(std::memory_order_relaxed)) {
        try {
          exposure_origin = std::make_shared<CandidateExposureOrigin>(
              CandidateExposureOrigin{std::move(*qpayload->exposure_id), exposure_generation});
        } catch (const std::bad_alloc&) {
          // The optional observation must not prevent the candidate list from arriving.
        }
      }
      // Kept only for an ordinary context: a secure context never reuses
      // ranking made with its context or learning (privacy spec section 5). An
      // auto-replaced answer belongs to the corrected reading, not this one.
      if (live && !is_batch && emoji_trigger.empty() && !secure &&
          qpayload->corrected_reading.empty())
        prefetch_candidates = response_candidates;
      if (!is_batch && emoji_trigger.empty() && !secure)
        corrected_reading = std::move(qpayload->corrected_reading);
      // DEV-1734: a reading the TIP offered as alt_readings is the Host's pick
      // between readings of the same romaji, not a typo correction (M35): the
      // candidates take it, and the preedit keeps the typed kana.
      if (!corrected_reading.empty() && std::find(alt_readings.begin(), alt_readings.end(),
                                                  corrected_reading) != alt_readings.end()) {
        ambiguous_choice = std::move(corrected_reading);
        corrected_reading.clear();
      }
    }
    DebugIpcLogEntry debug_entry{req_id,
                                 "QueryCandidates",
                                 reading,
                                 TopCandidateSurfaces(response_candidates),
                                 ElapsedMs(query_sent_at),
                                 false};
    auto record_debug = [&](bool stale_dropped) {
      debug_entry.stale_dropped = stale_dropped;
      RecordDebugIpc(std::move(debug_entry), secure, detailed_logging_allowed);
    };

    // The reading the candidates belong to; the rewriters match against it
    // (spec §20.8).
    const std::string& candidates_reading = !corrected_reading.empty()  ? corrected_reading
                                            : !ambiguous_choice.empty() ? ambiguous_choice
                                                                        : reading;
    auto tip_candidates = BuildTipCandidates(
        candidates_reading, std::move(response_candidates),
        !is_batch && number_rewriter_.load(std::memory_order_relaxed),
        !is_batch && katakana_rewriter_.load(std::memory_order_relaxed),
        !is_batch && !live && emoji_trigger.empty() &&
            symbol_rewriter_.load(std::memory_order_relaxed),
        is_batch ? std::vector<core::Candidate>{} : DynamicCandidates(candidates_reading),
        std::move(exposure_origin));

    // M10: discard stale responses.
    // Conditions for freshness:
    //   1. No newer QC is already queued (ipc_has_request_ false).
    //   2. ipc_pending_id_ still equals req_id — no commit/clear bumped it
    //      while this response was in-transit.
    bool is_fresh = false;
    const auto staleness_start = TipRuntimeLogger().enabled()
                                     ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      is_fresh = IsFreshQueryResult(ipc_has_request_, ipc_pending_id_, req_id) &&
                 ipc_pending_trace_id_ == trace_id;
    }
    if (staleness_start != std::chrono::steady_clock::time_point{}) {
      TracePhase(trace_id, logging::Phase::StalenessCheck,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                           staleness_start)
                     .count());
    }

    if (is_fresh && prefetch_candidates) {
      live_prefetch_ = {reading, left_context, learning_allowed, std::move(*prefetch_candidates)};
    }
    if (is_fresh) {
      if (!tip_candidates.empty()) {
        RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "ipc_candidates_received",
                   {{"request_id", req_id},
                    {"reading_length", static_cast<uint64_t>(reading.size())},
                    {"candidate_count", static_cast<uint64_t>(tip_candidates.size())},
                    {"result", SafeLogText("ok")}});
      }
      bool notify_ui = false;
      {
        std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
        if (!IsFreshQueryResult(ipc_has_request_, ipc_pending_id_, req_id) ||
            ipc_pending_trace_id_ != trace_id) {
          is_fresh = false;
        } else {
          candidates_ = std::move(tip_candidates);
          candidates_query_token_ = query_token;
          corrected_reading_result_.reset();
          if (!corrected_reading.empty())
            corrected_reading_result_ = CorrectedReadingResult{req_id, reading, corrected_reading};
          candidates_trace_id_ = trace_id;
          candidates_trace_start_ = trace_start;
          candidates_trace_pending_ = true;
          if (apply_live_preview && !candidate_window_show_pending_ && !candidates_.empty()) {
            const auto& first = candidates_.front();
            live_conversion_result_ =
                LiveConversionResult{req_id, reading, first.field.surface, trace_id, trace_start};
            // The display keeps neither the tag nor the segments of a candidate.
            live_conversion_result_->observable = IsHostConversionOf(first, reading) &&
                                                  first.field.tag != kEnglishCandidateTag &&
                                                  first.field.segments.empty();
          }
          cached_batch_segments_.clear();
          cached_batch_notice_.clear();
          if (candidate_window_show_pending_) {
            if (candidates_.empty()) {
              candidate_window_show_pending_ = false;
            } else {
              notify_ui = true;
            }
          }
        }
      }
      // Deliver every fresh ordinary response on the UI thread, including a
      // live result that arrived before Space was pressed.
      if (is_fresh && (notify_ui || (!is_batch && emoji_trigger.empty())))
        candidate_ui_.PostCandidatesReady();
    } else {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_stale_query_result",
                 {{"request_id", req_id}});
    }
    // Recorded after every lock is released: the debug window never holds up
    // the UI thread waiting on ipc_mtx_.
    record_debug(!is_fresh);

    ++next_id;
  }
}

void TextService::AdviseTextEditSink(ITfContext* context) {
  if (!context || SameComIdentity(context, text_edit_context_)) return;
  UnadviseTextEditSink();
  ITfSource* source = nullptr;
  if (FAILED(context->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source))) || !source)
    return;
  DWORD cookie = TF_INVALID_COOKIE;
  const HRESULT hr =
      source->AdviseSink(IID_ITfTextEditSink, static_cast<ITfTextEditSink*>(this), &cookie);
  source->Release();
  if (FAILED(hr)) return;
  text_edit_context_ = context;
  text_edit_context_->AddRef();
  text_edit_cookie_ = cookie;
}

void TextService::UnadviseTextEditSink() {
  reconversion_exposure_target_.reset();
  if (!text_edit_context_) return;
  ITfSource* source = nullptr;
  if (SUCCEEDED(
          text_edit_context_->QueryInterface(IID_ITfSource, reinterpret_cast<void**>(&source))) &&
      source) {
    source->UnadviseSink(text_edit_cookie_);
    source->Release();
  }
  text_edit_context_->Release();
  text_edit_context_ = nullptr;
  text_edit_cookie_ = TF_INVALID_COOKIE;
  reconversion_prefetch_pending_ = false;
}

STDMETHODIMP TextService::OnEndEdit(ITfContext* context, TfEditCookie cookie,
                                    ITfEditRecord* record) try {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!context || !record || !SameComIdentity(context, text_edit_context_)) return S_OK;
  StateAfter state_after{*this, context, cookie};
  const bool composition_unchanged = CheckLiveCompositionText(context, cookie);
  const bool after_tip_session = std::exchange(tip_edit_session_ran_, false);
  BOOL changed = FALSE;
  const bool selection_status_read = SUCCEEDED(record->GetSelectionStatus(&changed));
  // DEV-1845: a click or caret move that left the composition alone means a
  // later termination is not the app's edit for the last edit key. The TIP's
  // own session (a write the app ran after that key) moves the caret too.
  if (composition_unchanged && selection_status_read && changed && !after_tip_session)
    app_edit_key_passed_ = false;
  // The first edit after a commit opened the undo window is the commit's own
  // (TSF reports an edit session when it ends). Any later selection change,
  // a mouse click or an application edit, means the next Backspace no longer
  // erases the committed word, so the window closes (spec §4.1).
  if (undo_target_) {
    if (undo_target_->awaiting_commit_edit)
      undo_target_->awaiting_commit_edit = false;
    else if (!selection_status_read || changed)
      undo_target_.reset();
  }
  // The same for the commit undo (commit-undo-spec §4.2 item 5). The commit's
  // edit may end before or after its target is recorded, so the mark is set
  // inside that edit session.
  const bool commit_edit = std::exchange(commit_end_edit_pending_, false);
  if (!commit_edit && (!selection_status_read || changed))
    DropCommitUndoTarget(selection_status_read ? "selection_changed" : "selection_unread");
  if (!(commit_edit && after_tip_session) && reconversion_exposure_target_) {
    // A selection-only edit can select the exact committed range for reconversion.
    // A text edit (or an uninspectable edit) can replace it with unrelated text.
    Microsoft::WRL::ComPtr<IEnumTfRanges> updates;
    Microsoft::WRL::ComPtr<ITfRange> changed_range;
    ULONG fetched = 0;
    if (FAILED(record->GetTextAndPropertyUpdates(TF_GTP_INCL_TEXT, nullptr, 0, &updates)) ||
        !updates || updates->Next(1, &changed_range, &fetched) != S_FALSE || fetched != 0)
      reconversion_exposure_target_.reset();
  }
  if (!selection_status_read || !changed) return S_OK;
  reconversion_prefetch_pending_ = false;
  reconversion_prefetch_surface_.clear();
  ++reconversion_generation_;
  // A displayed list still refers to the old range. A later Enter must never
  // replace text at a location the user has moved away from.
  if (reconversion_range_) {
    LogReconversion("selection_changed", "discard_open_range");
    ClearReconversionState();
  }
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    reconversion_cache_surface_.clear();
    reconversion_cache_candidates_.clear();
    reconversion_cache_reading_.clear();
  }
  TF_SELECTION selected{};
  ULONG fetched = 0;
  if (FAILED(context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selected, &fetched)) ||
      fetched != 1 || !selected.range) {
    DropProofreadLeftRange();
    return S_OK;
  }
  if (!IsCaretAtEnd(selected.range, proofread_left_range_.Get(), cookie) ||
      !HoldsText(proofread_left_range_.Get(), proofread_mark_text_, cookie))
    DropProofreadLeftRange();
  BOOL empty = TRUE;
  const HRESULT hr = selected.range->IsEmpty(cookie, &empty);
  selected.range->Release();
  if (SUCCEEDED(hr) && !empty && preedit_kana_.empty() && !composition_) {
    reconversion_prefetch_pending_ = true;
    candidate_ui_.PostCandidatesReady();
  }
  return S_OK;
} catch (const std::bad_alloc&) {
  LogComBoundaryException("TextService::OnEndEdit", E_OUTOFMEMORY);
  return E_OUTOFMEMORY;
} catch (...) {
  LogComBoundaryException("TextService::OnEndEdit", E_FAIL);
  return E_FAIL;
}

bool TextService::ConvertReconversion(const ReconversionRequest& request, uint64_t& next_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace azookey::ipc;
  if (request.generation != reconversion_generation_.load()) {
    LogReconversion("ipc", "stale_before_send");
    return true;
  }
  std::vector<std::wstring> candidates;
  std::string reading;
  bool connected = true;
  bool responded = false;
  // The last step reached; logged once so a silent empty result has a reason.
  std::string_view outcome = "candidates";
  Envelope reverse;
  reverse.version = 1;
  reverse.request_id = next_id++;
  reverse.trace_id = request.trace_id;
  reverse.type = MessageType::ReverseConvert;
  {
    ScopedTracePhase phase(request.trace_id, logging::Phase::IpcSerialize);
    reverse.payload_json = BuildReverseConvertRequest({request.surface});
  }
  if (!ipc_client_.Send(reverse)) {
    connected = false;
    outcome = "reverse_send_failed";
  } else {
    std::optional<Envelope> reply;
    const bool got_reply = WaitForIpcResponseOrStop(kReconversionResponseTimeoutMs,
                                                    reverse.request_id, reverse.type, &reply);
    responded |= got_reply;
    const auto payload =
        got_reply ? ParseReverseConvertResponse(reply->payload_json) : std::nullopt;
    if (!got_reply) {
      connected = ipc_client_.IsConnected();
      outcome = "reverse_timeout";
    } else if (!payload) {
      outcome = "reverse_invalid";
    } else if (payload->reading.empty()) {
      outcome = "no_reading";
    } else if (request.generation != reconversion_generation_.load()) {
      outcome = "stale_after_reverse";
    } else {
      reading = payload->reading;
      QueryCandidatesRequest query;
      query.reading = payload->reading;
      query.max_candidates = max_candidates_.load(std::memory_order_relaxed);
      // This runs on every selection change. The live path bounds model work
      // and skips NLL reranking while retaining dictionary candidates.
      query.live = true;
      query.secure = false;
      query.learning_allowed = false;
      Envelope qenv;
      qenv.version = 1;
      qenv.request_id = next_id++;
      qenv.trace_id = request.trace_id;
      qenv.type = MessageType::QueryCandidates;
      {
        ScopedTracePhase phase(request.trace_id, logging::Phase::IpcSerialize);
        qenv.payload_json = BuildQueryCandidatesRequest(query);
      }
      if (!ipc_client_.Send(qenv)) {
        connected = false;
        outcome = "query_send_failed";
      } else {
        std::optional<Envelope> qres;
        const bool got_candidates = WaitForIpcResponseOrStop(kReconversionResponseTimeoutMs,
                                                             qenv.request_id, qenv.type, &qres);
        responded |= got_candidates;
        if (!got_candidates) {
          connected = ipc_client_.IsConnected();
          outcome = "query_timeout";
          if (connected) {
            // An idle timeout leaves the pipe usable. Cancel the slow query;
            // any reply racing with Cancel is ignored by the next receive loop.
            if (!SendCancelOutOfBand(qenv.request_id, kTimeoutCancelConnectTimeoutMs,
                                     kTimeoutCancelHandshakeTimeoutMs, request.trace_id)) {
              Envelope cancel;
              cancel.version = 1;
              cancel.request_id = next_id++;
              cancel.trace_id = request.trace_id;
              cancel.type = MessageType::Cancel;
              cancel.payload_json = BuildCancel({qenv.request_id});
              connected = ipc_client_.Send(cancel);
            }
          }
        } else if (const auto parsed = ParseQueryCandidatesResponse(qres->payload_json)) {
          for (const auto& candidate : parsed->candidates) {
            const std::wstring surface = Utf8ToWide(candidate.surface);
            if (!surface.empty() &&
                std::find(candidates.begin(), candidates.end(), surface) == candidates.end())
              candidates.push_back(surface);
          }
        } else {
          outcome = "query_invalid";
        }
      }
    }
  }
  if (!connected) {
    ipc_client_.Disconnect();
    NoteHostDeadlineMissed();
  } else if (responded) {
    NoteHostResponded();
  }
  if (request.generation != reconversion_generation_.load()) outcome = "stale_result";
  LogReconversion("ipc", outcome, S_OK, candidates.size());
  if (request.generation == reconversion_generation_.load()) {
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      if (request.generation != reconversion_generation_.load()) return connected;
      reconversion_cache_surface_ = Utf8ToWide(request.surface);
      reconversion_cache_candidates_ = candidates;
      reconversion_cache_reading_ = reading;
      reconversion_result_ = ReconversionResult{request.generation, reconversion_cache_surface_,
                                                std::move(candidates), std::move(reading)};
    }
    candidate_ui_.PostCandidatesReady();
  }
  return connected;
}

void TextService::ConvertBatch(uint64_t generation, const std::string& reading,
                               const std::string& raw_romaji, const std::string& mode,
                               const std::string& trace_id, bool english_candidates, bool secure,
                               std::shared_ptr<const core::CustomRomajiTable> romaji_table) {
  // DEV-1745: a secure batch never asks for English candidates.
  english_candidates = english_candidates && !secure;
  using namespace azookey::ipc;
  core::AiPrivacy privacy;
  std::string backend;
  {
    std::lock_guard lock(ipc_mtx_);
    privacy = ipc_pending_ai_privacy_;
    backend = ipc_pending_ai_backend_;
  }
  std::vector<BatchConversionSegment> segments;
  // Split raw input first so every AI request keeps its corresponding kana.
  const bool has_raw = !raw_romaji.empty();
  std::vector<core::BatchRomajiChunk> chunks;
  if (has_raw) {
    chunks = core::SplitBatchRomaji(raw_romaji, core::kIpcChunkBytes, std::move(romaji_table));
  } else {
    for (auto& chunk : core::SplitBatchConversion(reading, core::kIpcChunkBytes))
      chunks.push_back({{}, std::move(chunk)});
  }
  if (chunks.size() > 1 && !ipc_host_oob_cancel_) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "batch_chunking_unsupported");
    chunks = {{raw_romaji, reading}};
  }
  // M60 §4.1.1: only a neural batch sent as one request can pair its romaji
  // with the one segment the Host may return.
  const bool english = english_candidates && mode == "neural" && chunks.size() == 1 && has_raw;
  bool failed = false;
  const auto rearm_neural = [&](const std::wstring& notice) {
    if (mode != "ai-cleanup") return false;
    std::lock_guard lock(ipc_mtx_);
    if (ipc_stop_.load() || ipc_pending_id_ != generation || ipc_has_request_) return false;
    ipc_pending_batch_mode_ = "neural";
    ipc_pending_batch_notice_ = notice;
    ipc_has_request_ = true;
    ipc_inflight_id_ = 0;
    ipc_inflight_trace_id_.clear();
    return true;
  };
  uint64_t active_id = generation;
  std::wstring failure_notice;
  // The Host serves a connection in order, so a batch no one waits for any
  // more is canceled and the connection dropped. The reconnect that follows is
  // the TIP's own: the batch Space and Enter wait for it (spec §8.3, DEV-2140).
  const auto drop_to_cancel = [&] {
    SendCancelOutOfBand(active_id, trace_id);
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      ipc_reconnect_after_batch_drop_ = true;
    }
    ipc_client_.Disconnect();
  };
  for (const auto& chunk : chunks) {
    if (failed) break;
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      if (ipc_stop_.load() || ipc_pending_id_ != generation || ipc_has_request_) {
        ipc_inflight_id_ = 0;
        ipc_inflight_trace_id_.clear();
        return;
      }
      active_id = ++ipc_pending_id_;
      generation = active_id;
      ipc_inflight_id_ = active_id;
      ipc_inflight_trace_id_ = trace_id;
    }
    QueryBatchConversionRequest request;
    request.reading = ApplyCompositionSymbols(chunk.reading);
    // M63 section 9.4 / DEV-1745: the romaji split the batch above, but a
    // secure field sends the kana only.
    if (!secure) request.raw_romaji = chunk.raw_romaji;
    request.mode = mode;
    request.ai_allowed = privacy.ai;
    request.external_ai_allowed = privacy.external;
    request.ai_backend = backend;
    request.max_candidates = max_candidates_.load(std::memory_order_relaxed);
    request.auto_punctuation = batch_auto_punctuation_.load(std::memory_order_relaxed);
    request.english_candidates = english;
    request.secure = secure;
    Envelope envelope;
    envelope.request_id = active_id;
    envelope.trace_id = trace_id;
    envelope.type = MessageType::QueryBatchConversion;
    {
      ScopedTracePhase phase(trace_id, logging::Phase::IpcSerialize);
      envelope.payload_json = BuildQueryBatchConversionRequest(request);
    }
    const auto encoded = Serialize(envelope);
    if (!encoded || encoded->size() >= kMaxFrameSize || !ipc_client_.Send(envelope)) {
      if (!ipc_client_.IsConnected()) {
        if (rearm_neural(failure_notice)) return;
        RearmPendingQuery(generation);
        return;
      }
      failed = true;
      break;
    }
    const auto wait_ms = mode == "ai-cleanup"
                             ? (backend == "openai" && privacy.external
                                    ? local_settings_.AiSnapshot().timeout_ms + 5000
                                    : 35000)
                             : 30000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    std::optional<QueryBatchConversionResponse> result;
    while (std::chrono::steady_clock::now() < deadline && ipc_client_.IsConnected()) {
      bool stale;
      {
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        stale = ipc_stop_.load() || ipc_pending_id_ != generation || ipc_has_request_;
      }
      if (stale) {
        drop_to_cancel();
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        ipc_inflight_id_ = 0;
        ipc_inflight_trace_id_.clear();
        return;
      }
      auto response = ipc_client_.ReceiveWithTimeout(50, deadline);
      if (!response) continue;
      if (response->request_id != active_id || response->trace_id != trace_id ||
          response->type != MessageType::QueryBatchConversion)
        continue;
      result = ParseQueryBatchConversionResponse(response->payload_json);
      NoteHostResponded();
      break;
    }
    if (!result && !ipc_client_.IsConnected()) {
      if (rearm_neural(failure_notice)) return;
      RearmPendingQuery(generation);
      return;
    }
    if (result && result->segments.empty() && !result->full_surface.empty()) {
      CandidateField candidate;
      candidate.reading = request.reading;
      candidate.surface = result->full_surface;
      candidate.source = "model";
      result->segments.push_back({request.reading, {std::move(candidate)}});
    }
    if (result && result->canceled) failure_notice.clear();
    if (mode == "ai-cleanup" && result && !result->canceled && result->error_class) {
      const auto notice = BatchAiFailureNotice(*result->error_class);
      if (!notice.empty()) failure_notice = notice;
    }
    if (!result || result->partial || result->canceled || result->segments.empty()) {
      if (mode == "ai-cleanup" && (!result || !result->canceled)) {
        if (!result && std::chrono::steady_clock::now() >= deadline)
          failure_notice = BatchAiFailureNotice("Timeout");
      }
      if (!result && std::chrono::steady_clock::now() >= deadline)
        ipc_client_.FinishTraceRequest(active_id, core::EtwResult::Timeout);
      if (!result || !result->canceled) drop_to_cancel();
      failed = true;
      break;
    }
    for (auto& segment : result->segments) {
      if (segment.candidates.empty())
        segment.candidates = BuildLocalFallbackCandidates(segment.reading);
      segments.push_back(std::move(segment));
    }
  }
  if (failed) {
    if (rearm_neural(failure_notice)) return;
    segments = {{reading, BuildLocalFallbackCandidates(reading)}};
  }
  bool notify = false;
  {
    std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
    ipc_inflight_id_ = 0;
    ipc_inflight_trace_id_.clear();
    if (ipc_pending_id_ != generation || ipc_has_request_ || segments.empty()) return;
    cached_batch_segments_ = std::move(segments);
    cached_batch_notice_ = failure_notice.empty() ? ipc_pending_batch_notice_ : failure_notice;
    ipc_pending_batch_notice_.clear();
    const auto& first = cached_batch_segments_.front();
    candidates_ = BuildTipCandidates(first.reading, first.candidates, false, false);
    candidates_trace_id_ = trace_id;
    candidates_trace_start_ = ipc_pending_trace_start_;
    candidates_trace_pending_ = true;
    notify = candidate_window_show_pending_;
  }
  if (notify) candidate_ui_.PostCandidatesReady();
}

void TextService::QueryPendingPrediction(uint64_t& next_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  std::optional<PredictionRequest> request;
  {
    std::lock_guard lock(ipc_mtx_);
    if (prediction_settings_changed_.load(std::memory_order_acquire) ||
        prediction_settings_refreshing_.load(std::memory_order_acquire)) {
      ipc_prediction_request_.reset();  // UI thread will requeue after re-evaluating privacy.
      return;
    }
    if (ipc_has_request_) return;  // Host MarkLatest is shared with conversion queries.
    request = std::move(ipc_prediction_request_);
    ipc_prediction_request_.reset();
  }
  if (request && !ipc_host_query_predictions_)
    LogPredictionOnce(PredictionLogReason::HostUnsupported);
  if (!request || !ipc_host_query_predictions_ || secure_input_.load(std::memory_order_relaxed) ||
      !prediction_allowed_.load(std::memory_order_relaxed))
    return;
  const auto retry_dropped_request = [&] {
    if (ipc_stop_.load(std::memory_order_relaxed)) return;
    LogPredictionOnce(PredictionLogReason::ResponseDropped);
    bool notify = false;
    {
      std::lock_guard lock(ipc_mtx_);
      if (prediction_generation_ == request->generation) {
        prediction_retry_generation_.store(request->generation, std::memory_order_release);
        notify = true;
      }
    }
    if (notify) candidate_ui_.PostCandidatesReady();
  };
  if (prediction_settings_changed_.load(std::memory_order_acquire) ||
      prediction_settings_refreshing_.load(std::memory_order_acquire) ||
      !prediction_allowed_.load(std::memory_order_relaxed)) {
    retry_dropped_request();
    return;
  }
  ipc::QueryPredictionsRequest payload;
  payload.kana = request->kana;
  payload.left_side_context = request->left_side_context;
  payload.mode = "word";
  // The Host also refuses a secure query (DEV-1829); unmarked is secure.
  payload.secure = request->secure || secure_input_.load(std::memory_order_relaxed);
  ipc::Envelope envelope;
  envelope.version = 1;
  envelope.request_id = next_id++;
  envelope.trace_id = request->trace_id;
  envelope.type = ipc::MessageType::QueryPredictions;
  {
    ScopedTracePhase phase(request->trace_id, logging::Phase::IpcSerialize);
    envelope.payload_json = ipc::BuildQueryPredictionsRequest(payload);
  }
  {
    std::lock_guard lock(ipc_mtx_);
    if (prediction_generation_ != request->generation) return;
    ipc_inflight_id_ = envelope.request_id;
    ipc_inflight_trace_id_ = envelope.trace_id;
  }
  const auto clear_inflight = [&] {
    std::lock_guard lock(ipc_mtx_);
    if (ipc_inflight_id_ == envelope.request_id) {
      ipc_inflight_id_ = 0;
      ipc_inflight_trace_id_.clear();
    }
  };
  // The settings watcher may revoke permission while the payload is built.
  if (prediction_settings_changed_.load(std::memory_order_acquire) ||
      prediction_settings_refreshing_.load(std::memory_order_acquire) ||
      secure_input_.load(std::memory_order_relaxed) ||
      !prediction_allowed_.load(std::memory_order_relaxed)) {
    clear_inflight();
    retry_dropped_request();
    return;
  }
  const auto sent_at = std::chrono::steady_clock::now();
  if (!ipc_client_.Send(envelope)) {
    clear_inflight();
    retry_dropped_request();
    return;
  }
  std::optional<ipc::Envelope> response;
  const bool received = WaitForIpcResponseOrStop(kQueryCandidatesFastTimeoutMs, envelope.request_id,
                                                 ipc::MessageType::QueryPredictions, &response);
  clear_inflight();
  if (!received || !response) {
    retry_dropped_request();
    return;
  }
  NoteHostResponded();
  auto parsed = ipc::ParseQueryPredictionsResponse(response->payload_json);
  if (!parsed || !parsed->ok) {
    retry_dropped_request();
    return;
  }
  DebugIpcLogEntry debug_entry{envelope.request_id, "QueryPredictions",
                               request->kana,       TopCandidateSurfaces(parsed->predictions),
                               ElapsedMs(sent_at),  false};
  bool notify = false;
  {
    std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
    if (prediction_generation_ == request->generation && !ipc_has_request_ &&
        !ipc_prediction_request_) {
      prediction_result_ =
          PredictionResult{request->generation, request->kana, request->left_side_context,
                           std::move(parsed->predictions)};
      notify = true;
    }
  }
  debug_entry.stale_dropped = !notify;
  RecordDebugIpc(std::move(debug_entry), request->secure, request->detailed_logging_allowed);
  if (notify)
    candidate_ui_.PostCandidatesReady();
  else
    retry_dropped_request();
}

std::string TextService::CaptureLeftContext(ITfContext* context, bool secure) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (secure || !context) return {};
  ITfRange* composition_range =
      composition_ && SameComIdentity(context, active_context_) ? composition_range_ : nullptr;
  return ReadLeftContext(context, composition_range, client_id_,
                         local_settings_.MaxContextLengthSnapshot());
}

std::string TextService::CurrentActionTraceId() const {
  return active_key_trace_active_ ? active_key_trace_id_ : NewTraceIdNoThrow();
}

// The executable name only, never the window class, which an app fills with any
// text it likes (app-profile-spec §3.1).
std::optional<ipc::AppIdentity> TextService::AppToSend(bool secure, bool learning_allowed) {
  if (secure || !learning_allowed) return std::nullopt;
  auto name = foreground_app_.ProcessName();
  if (name.empty()) return std::nullopt;
  return ipc::AppIdentity{std::move(name), {}};
}

std::string TextService::PostQueryCandidates(ITfContext* context, const std::string& reading,
                                             bool live, const std::string& emoji_trigger,
                                             const std::string& remaining_reading) {
  const auto privacy = ResolvePrivacy(context, false);
  const std::string left_context = CaptureLeftContext(context, privacy.secure);
  const bool apply_live_preview = live && emoji_trigger.empty() && !privacy.secure &&
                                  !core_input_active_ && local_settings_.LiveConversionSnapshot();
  // Segment-editing-spec §5.1: the typed romaji spells the whole reading, not
  // its front, so the first segment's query sends none of what rides on it
  // (English and mixed candidates, other readings, the typo keys).
  const bool typed_keys = remaining_reading.empty();
  // M60 §4.1 / §6.2: English candidates join only the candidate window
  // (live = false), and the romaji goes only while it still spells the reading.
  // The romaji is the user's input, so a secure field never sends it (DEV-1745).
  const bool english =
      typed_keys && !live && emoji_trigger.empty() && !privacy.secure && EnglishCandidatesEnabled();
  std::string raw_romaji = english ? EnglishRawRomajiFor(reading) : std::string{};
  // M63 section 9.1: mixed_english rides on the M60 fields.
  const bool mixed_english =
      !raw_romaji.empty() && !MixedEnglishRawRomajiFor(reading, privacy.secure).empty();
  // DEV-1734: the window query compares the readings of an ambiguous "nn" +
  // vowel; the per-key query keeps the typed reading. A secure field drops a
  // corrected reading (below), so it sends no other reading to convert either.
  auto alt_readings = typed_keys && !live && emoji_trigger.empty() && !privacy.secure
                          ? AltReadingsFor(reading, kWindowAmbiguousPositions)
                          : std::vector<std::string>{};
  // M55 (typo-correction-learning-spec sections 12.12.2 and 12.13): the keys
  // for the typo correction of the per-key and window queries, never for a
  // secure field. ServeConnection drops them for a Host without "raw_keys".
  auto raw_keys =
      typed_keys && emoji_trigger.empty() && !privacy.secure ? RawKeysFor(reading) : std::string{};
  // app-profile-spec §3.1: only the candidate window's query names the app.
  auto app = !live && emoji_trigger.empty() ? AppToSend(privacy.secure, privacy.learning_allowed)
                                            : std::nullopt;
  RunBeforeCandidateQueryHook();
  std::scoped_lock lock(candidates_mtx_, ipc_mtx_);
  ipc_pending_secure_ = privacy.secure;
  ipc_pending_learning_allowed_ = privacy.learning_allowed;
  ipc_pending_detailed_logging_allowed_ = privacy.detailed_logging_allowed;
  ipc_pending_reading_ = reading;
  ipc_pending_left_context_ = left_context;
  ipc_pending_live_ = live;
  ipc_pending_emoji_trigger_ = emoji_trigger;
  ipc_pending_english_candidates_ = !raw_romaji.empty();
  ipc_pending_mixed_english_ = mixed_english;
  ipc_pending_raw_romaji_ = std::move(raw_romaji);
  ipc_pending_alt_readings_ = std::move(alt_readings);
  ipc_pending_raw_keys_ = std::move(raw_keys);
  ipc_pending_app_ = std::move(app);
  ipc_pending_remaining_reading_ = remaining_reading;
  ipc_pending_query_token_ = ++ipc_query_token_seq_;
  ipc_pending_exposure_generation_ = exposure_generation_.load(std::memory_order_relaxed);
  ipc_pending_batch_mode_.clear();
  ipc_pending_batch_notice_.clear();
  ipc_pending_trace_id_ = CurrentActionTraceId();
  ipc_pending_trace_start_ = active_key_trace_start_;
  ipc_pending_is_batch_ = false;
  ipc_pending_is_live_conversion_ = false;
  ipc_pending_apply_live_preview_ = apply_live_preview;
  ipc_pending_auto_punctuation_ = false;
  // DEV-2628: an answer to an earlier query is fresh until the id moves. One
  // that arrived since the caller cleared the cache is dropped here, and a later
  // one is stale, so a window that waits sees only the answer to this query.
  candidates_.clear();
  candidates_query_token_ = 0;
  candidate_window_show_pending_ = !live && remaining_reading.empty();
  ++ipc_pending_id_;
  ipc_has_request_ = true;
  CancelInflightWindowQueryLocked();
  ipc_cv_.notify_one();
  return left_context;
}

// A newer request makes the answer of an in-flight window query stale. Cancel
// it, so the newer one does not wait out the window deadline (DEV-1665). Other
// in-flight requests (per-key, prediction, reconversion) are left alone.
void TextService::CancelInflightWindowQueryLocked() {
  if (ipc_inflight_window_query_id_ == 0 || ipc_inflight_window_query_id_ != ipc_inflight_id_)
    return;
  ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}), false,
                             ipc_inflight_id_, 0, ipc_inflight_trace_id_});
  ipc_inflight_window_query_id_ = 0;
  TrimIpcSendQueueLocked();
}

std::string TextService::PostQueryLiveConversion(ITfContext* context, const std::string& reading,
                                                 LiveRequestTiming timing) {
  const auto privacy = ResolvePrivacy(context, false);
  if (privacy.secure) {
    // The M14 wire request has no privacy bit. Keep the local reading instead
    // of asking the Host to consult user dictionaries in a secure context.
    CancelPendingQueriesForLifecycle();
    live_display_reading_.clear();
    live_display_surface_.clear();
    live_display_segments_.clear();
    live_display_auto_punctuation_ = false;
    live_carries_.clear();
    return {};
  }
  const std::string left_context = CaptureLeftContext(context, false);
  // M63 sections 5 and 9.1: the raw romaji, only under every condition.
  std::string raw_romaji = MixedEnglishRawRomajiFor(reading, privacy.secure);
  // Section 7.1.1: the timing of the insertion is the TIP's decision, carried in
  // this request only.
  const auto punctuation = EffectiveDynamicPunctuation();
  const bool live_conversion = local_settings_.LiveConversionSnapshot();
  live_query_reading_ = reading;
  if (timing == LiveRequestTiming::Edit && UsesIdleTimer(punctuation, live_conversion)) {
    ArmIdlePunctuationTimer();
  } else {
    punctuation_timer_.Cancel(DelayedActionTimer::kIdle);
  }
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  ipc_pending_auto_punctuation_ = AutoPunctuationFor(punctuation, live_conversion, timing);
  ipc_pending_punctuation_style_ = punctuation.style;
  ipc_pending_reading_ = reading;
  ipc_pending_left_context_ = left_context;
  ipc_pending_live_ = true;
  ipc_pending_secure_ = privacy.secure;
  ipc_pending_learning_allowed_ = privacy.learning_allowed;
  ipc_pending_detailed_logging_allowed_ = privacy.detailed_logging_allowed;
  ipc_pending_mixed_english_ = !raw_romaji.empty();
  ipc_pending_raw_romaji_ = std::move(raw_romaji);
  ipc_pending_alt_readings_.clear();
  // QueryLiveConversion has no raw_keys, and the QueryCandidates fallback for a
  // Host before M14 has no "raw_keys" either.
  ipc_pending_raw_keys_.clear();
  ipc_pending_app_.reset();  // QueryLiveConversion has no app.
  ipc_pending_remaining_reading_.clear();
  ipc_pending_query_token_ = ++ipc_query_token_seq_;
  ipc_pending_english_candidates_ = false;
  ipc_pending_batch_mode_.clear();
  ipc_pending_batch_notice_.clear();
  ipc_pending_trace_id_ = CurrentActionTraceId();
  ipc_pending_trace_start_ = active_key_trace_start_;
  ipc_pending_emoji_trigger_.clear();
  ipc_pending_is_batch_ = false;
  ipc_pending_is_live_conversion_ = true;
  ipc_pending_apply_live_preview_ = false;
  ++ipc_pending_id_;
  ipc_has_request_ = true;
  CancelInflightWindowQueryLocked();
  ipc_cv_.notify_one();
  return left_context;
}

// One evaluation for every outbound route. The M46 secure axis and the AI
// privacy axes are resolved from the same foreground-app lookup and the same
// single input-scope probe, so a batch conversion, a commit and a prediction
// cannot disagree about whether the current context is secure.
TextService::PrivacyDecision TextService::ResolvePrivacy(ITfContext* context, bool evaluate_ai,
                                                         std::optional<TfEditCookie> edit_cookie) {
  AZOOKEY_ASSERT_UI_THREAD();
  InputGateDecision gate;
  const auto decision = EvaluatePrivacy(context, evaluate_ai, edit_cookie, &gate);
  LogInputGateOnChange(gate, decision.secure);
  secure_input_.store(decision.secure, std::memory_order_relaxed);
  typo_learning_allowed_.store(decision.learning_allowed, std::memory_order_relaxed);
  if (decision.secure || !decision.learning_allowed) InvalidateCandidateExposure();
  if (!decision.learning_allowed) ResetTypoTracking();
  if (decision.secure) {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    corrected_reading_result_.reset();
  }
  prediction_allowed_.store(decision.prediction_allowed, std::memory_order_relaxed);
  detailed_logging_allowed_.store(decision.detailed_logging_allowed, std::memory_order_relaxed);
  // The debug window paints body text only under the current decision; stored
  // entries were already gated when recorded (legacy-parity-spec §8.3).
  const std::pair paint_policy{decision.secure, decision.detailed_logging_allowed};
  if (debug_paint_policy_ != paint_policy) {
    debug_paint_policy_ = paint_policy;
    core::PrivacyPolicy policy;
    policy.secure = decision.secure;
    policy.detailed_logging_allowed = decision.detailed_logging_allowed;
    policy.learning_allowed = decision.learning_allowed;
    debug_window_.SetPrivacyPolicy(policy);
  }
  // Spec §6: the indicator reflects the same decision every route just used.
  candidate_ui_.SetSecureState(decision.secure, decision.show_secure_indicator);
  return decision;
}

// The decision alone: no state, indicator, log or tracking changes, so a caller
// that only reads it (M67 at a focus change) leaves M46 exactly as it was.
TextService::PrivacyDecision TextService::EvaluatePrivacy(ITfContext* context, bool evaluate_ai,
                                                          std::optional<TfEditCookie> edit_cookie,
                                                          InputGateDecision* gate_out) {
  AZOOKEY_ASSERT_UI_THREAD();
  static const std::vector<std::string> kNoUserSecureApps;
  const auto ai_settings = local_settings_.AiSnapshot();
  PrivacyDecision decision;
  decision.show_secure_indicator = ai_settings.show_secure_indicator;
  decision.ai = ai_settings.privacy;
  decision.external_ai_needs_consent = ai_settings.external_ai_needs_consent;
  decision.backend = ai_settings.backend;
  decision.detailed_logging_allowed = ai_settings.privacy_policy.detailed_logging_allowed;
  decision.learning_allowed = ai_settings.privacy_policy.learning_allowed;
  decision.prediction_allowed = ai_settings.prediction_allowed;

  const auto app = foreground_app_.Get();
  const auto settings = local_settings_.Snapshot();
  auto gate = EvaluateInputGate(context, client_id_, edit_cookie, !ai_settings.auto_secure_input);
  // Automatic detection is optional; explicit secure mode and app-disabled
  // keyboard input remain independent safety contracts (privacy spec section 4).
  decision.secure =
      ai_settings.privacy_policy.secure || gate.keyboard_disabled ||
      (ai_settings.auto_secure_input &&
       (!app.resolved || gate.secure ||
        core::IsSecureApp(app.process_name,
                          settings.secure_apps ? *settings.secure_apps : kNoUserSecureApps,
                          WindowsAppNameEqual)));
  if (evaluate_ai && (!app.resolved || !gate.ai_allowed)) decision.ai = {};
  if (settings.profiles) {
    const ipc::json::Value value(settings.profiles->Resolve(app, WindowsAppNameEqual));
    const auto mode = value.GetString("privacyMode").value_or("inherit");
    if (mode == "secure") {
      decision.secure = true;
      decision.prediction_allowed = false;
      if (evaluate_ai) decision.ai = {};
    } else if (mode == "private") {
      if (evaluate_ai) decision.ai.external = decision.external_ai_needs_consent = false;
      decision.detailed_logging_allowed = false;
      decision.learning_allowed = false;
    }
    if (evaluate_ai) {
      const auto profile_backend = value.GetString("aiBackend").value_or("auto");
      if (profile_backend != "auto") decision.backend = profile_backend;
      if (decision.backend == "local-zenzai")
        decision.ai.external = decision.external_ai_needs_consent = false;
    }
  }
  // IS_PRIVATE asks the IME not to learn; prediction stays (spec section 3 `private`).
  if (gate.scope.private_scope || (!gate.learning_allowed && (!gate.secure || decision.secure)))
    decision.learning_allowed = false;
  if (decision.secure) {
    decision.ai = {};
    decision.learning_allowed = false;
    decision.prediction_allowed = false;
  }
  // Only the consent is missing while AI candidates stay allowed: a cleared
  // decision (the field, the app, secure) took external AI away for another cause.
  if (!evaluate_ai || !decision.ai.ai) decision.external_ai_needs_consent = false;
  // Development body logging requires a scope that was actually read.
  decision.detailed_logging_allowed &= !decision.secure && app.resolved && gate.ai_allowed &&
                                       gate.scope.status == InputScopeProbeStatus::Read;
  decision.auto_secure_input = ai_settings.auto_secure_input;
  decision.scope_status = gate.scope.status;
  decision.field = gate.scope.field;
  if (gate_out) *gate_out = std::move(gate);
  return decision;
}

void TextService::PostBatchConversion(const std::string& reading, const std::string& raw_romaji,
                                      ITfContext* context) {
  const bool ai_cleanup = batch_conversion_ai_cleanup_.load(std::memory_order_relaxed);
  const auto decision = ResolvePrivacy(context, ai_cleanup);
  const auto backend = decision.backend;
  const auto privacy = decision.ai;
  batch_learning_allowed_ = !ai_cleanup || privacy.ai;
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  ipc_pending_ai_privacy_ = privacy;
  ipc_pending_ai_backend_ = backend;
  ipc_pending_reading_ = reading;
  ipc_pending_left_context_.clear();
  ipc_pending_emoji_trigger_.clear();
  ipc_pending_raw_romaji_ = raw_romaji;
  ipc_pending_alt_readings_.clear();
  ipc_pending_raw_keys_.clear();  // QueryBatchConversion has no raw_keys.
  ipc_pending_app_.reset();       // Nor an app.
  ipc_pending_remaining_reading_.clear();
  ipc_pending_query_token_ = ++ipc_query_token_seq_;
  ipc_pending_batch_table_ = batch_romaji_table_;
  // ai-cleanup stays without English even when it falls back to neural, and a
  // secure field asks for none (DEV-1745). The request says whether it is
  // secure (M63 section 9.4).
  ipc_pending_english_candidates_ = !ai_cleanup && !decision.secure && EnglishCandidatesEnabled();
  ipc_pending_mixed_english_ = false;
  ipc_pending_secure_ = decision.secure;
  ipc_pending_batch_mode_ = ai_cleanup ? "ai-cleanup" : "neural";
  ipc_pending_batch_notice_.clear();
  ipc_pending_trace_id_ = CurrentActionTraceId();
  ipc_pending_trace_start_ = active_key_trace_start_;
  ipc_pending_is_batch_ = true;
  ipc_pending_is_live_conversion_ = false;
  ipc_pending_apply_live_preview_ = false;
  ipc_pending_auto_punctuation_ = false;
  ++ipc_pending_id_;
  ipc_has_request_ = true;
  ipc_cv_.notify_one();
}

std::vector<core::Candidate> TextService::CoreCandidatesFromCache() {
  std::lock_guard<std::mutex> lock(candidates_mtx_);
  core_cached_metadata_ = candidates_;
  std::vector<core::Candidate> result;
  result.reserve(core_cached_metadata_.size());
  for (const auto& item : core_cached_metadata_) {
    core::Candidate candidate;
    candidate.surface = item.field.surface;
    candidate.reading = item.field.reading;
    candidate.score = item.field.score;
    candidate.description = item.description;
    result.push_back(std::move(candidate));
  }
  return result;
}

// Applies the marked-text actions that follow a completed commit in one core
// result. The document commit has already happened, so failures here never
// roll the key back; the next key or preedit update repairs the display.
void TextService::ApplyPostCommitActions(ITfContext* context,
                                         const std::vector<core::ClientAction>& actions) try {
  bool preedit_update_needed = false;
  bool commit_pending = false;
  for (const auto& action : actions) {
    if (std::holds_alternative<core::QueryCandidates>(action)) continue;
    if (FAILED(ApplyClientAction(context, action, preedit_update_needed, commit_pending))) break;
  }
  preedit_kana_ = input_state_.confirmed_kana();
  romaji_ = input_state_.pending_romaji();
  selected_candidate_idx_ = static_cast<int>(input_state_.selected_index());
  if (preedit_update_needed) (void)RequestPreeditUpdate(context);
  for (const auto& action : actions) {
    if (!std::holds_alternative<core::QueryCandidates>(action)) continue;
    if (FAILED(ApplyClientAction(context, action, preedit_update_needed, commit_pending))) break;
  }
} catch (...) {
  // Rolling back here would undo state for text already in the document.
  LogComBoundaryException("TextService::ApplyPostCommitActions", E_FAIL);
}

// Spec §6.1: a key other than a hex digit, Backspace, Enter or Esc ends Unicode
// input (commit the value; cancel when empty; beep and cancel when it names no
// scalar value) and is then handled as if typed from Idle. Doing it before the
// key is classified keeps OnTestKeyDown and OnKeyDown on the same decision and
// lets legacy pre-processing (batch, number rewriter) see the key normally.
HRESULT TextService::FinishUnicodeInputBeforeKey(ITfContext* context, WPARAM key,
                                                 uint32_t modifiers) {
  if (!UnicodeInputActive() || committing_ || IsModifierOnlyKey(key)) return S_OK;
  if (const auto event = MapTipKey(key, modifiers, false, false, true)) {
    switch (event->action) {
      case core::UserAction::Input:
        if (IsUnicodeHexKey(key, modifiers)) return S_OK;
        break;
      case core::UserAction::Backspace:
      case core::UserAction::Commit:
      case core::UserAction::Cancel:
        return S_OK;
      default:
        // Mode and M18 keys act beside the buffer without ending it.
        return S_OK;
    }
  }
  const std::string& hex = input_state_.unicode_hex();
  const bool valid = IsUnicodeScalarHex(hex);
  if (!hex.empty() && !valid) PlayBeep();
  const core::UserActionEvent finish{valid ? core::UserAction::Commit : core::UserAction::Cancel, 0,
                                     0, 0};
  return ApplyInputStateResult(context, input_state_.HandleEvent(finish));
}

bool TextService::ClaimsDebugWindowKey(ITfContext* context) const {
  // The key paths reach this only after the same open / alphanumeric /
  // disabled-context gate; the preserved-key path checks it here.
  return DebugWindowKeyEnabled() && keyboard_open_ && !alnum_mode_ &&
         !azookey::tsf::IsContextKeyboardDisabled(context);
}

bool TextService::UnicodeInputActive() const {
  return core_input_active_ && input_state_.kind() == core::InputStateKind::UnicodeInput;
}

bool TextService::UnicodeInputRouted(const std::optional<core::UserActionEvent>& key_event,
                                     bool has_preedit, bool cand_visible) const {
  if (UnicodeInputActive()) return true;
  if (!IsActionKey(key_event, core::UserAction::StartUnicodeInput)) return false;
  // TIP-owned compositions (emoji query, bracket pair, batch accumulation,
  // reconversion list) cannot hand their text to core.
  if (emoji_mode_ != EmojiMode::Inactive || bracket_composition_ || !batch_raw_romaji_.empty() ||
      reconversion_list_)
    return false;
  if (!has_preedit && !cand_visible) return true;
  // From a reading, core commits it first; only a core-owned reading qualifies,
  // under the same gate as OnKeyDown's core block.
  const auto kind = input_state_.kind();
  return core_input_active_ && ((!cand_visible && (kind == core::InputStateKind::Composing ||
                                                   kind == core::InputStateKind::Previewing)) ||
                                kind == core::InputStateKind::Selecting);
}

void TextService::PlayBeep() {
#ifdef AZOOKEY_TSF_TESTING
  ++beep_count_;
#endif
  MessageBeep(MB_OK);
}

void TextService::ToggleDebugWindow() {
  AZOOKEY_ASSERT_UI_THREAD();
  debug_window_.Toggle();
}

// Ctrl+Shift+Backspace (spec §7.2): forget the pairs of the last learning
// observation this TIP sent. Fire-and-forget on the existing queue; the Host
// replies, so the item waits for its response like CommitObservation.
bool TextService::ClaimsForgetKey(ITfContext* context) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (last_learned_commit_pairs_.empty()) return false;
  if (context && !ResolvePrivacy(context, false).secure) return true;
  last_learned_commit_pairs_.clear();
  return false;
}

void TextService::ForgetLastCommit(ITfContext* context) {
  AZOOKEY_ASSERT_UI_THREAD();
  auto pairs = std::move(last_learned_commit_pairs_);
  last_learned_commit_pairs_.clear();
  try {
    // M46: no learning traffic leaves a secure context, including the forget
    // that would name a pair. The record is dropped either way.
    if (!context || ResolvePrivacy(context, false).secure) return;
    for (auto& [reading, surface] : pairs) {
      ipc::ForgetLearningEntryRequest request;
      request.store = "learning";
      request.reading = std::move(reading);
      request.surface = std::move(surface);
      PostIpcSend(ipc::MessageType::ForgetLearningEntry,
                  ipc::BuildForgetLearningEntryRequest(request), true);
    }
  } catch (...) {
    // Best effort like the observation it undoes; the key has been handled.
  }
}

void TextService::RecordDebugIpc(DebugIpcLogEntry entry, bool secure,
                                 bool detailed_logging_allowed) noexcept {
  core::PrivacyPolicy privacy;
  privacy.secure = secure;
  privacy.detailed_logging_allowed = detailed_logging_allowed;
  debug_window_.RecordIpc(std::move(entry), privacy);
}

void TextService::RegisterDebugPreservedKey() {
  debug_preserved_key_registered_ = false;
  // A release build leaves F10 to the application entirely.
  if (!DebugWindowKeyEnabled() || !thread_mgr_) return;
  ITfKeystrokeMgr* key_mgr = nullptr;
  if (FAILED(
          thread_mgr_->QueryInterface(IID_ITfKeystrokeMgr, reinterpret_cast<void**>(&key_mgr))) ||
      !key_mgr)
    return;
  static constexpr wchar_t kDescription[] = L"azooKey debug window";
  const TF_PRESERVEDKEY key{VK_F10, 0};
  debug_preserved_key_registered_ =
      SUCCEEDED(key_mgr->PreserveKey(client_id_, kDebugWindowPreservedKeyGuid, &key, kDescription,
                                     static_cast<ULONG>(std::size(kDescription) - 1)));
  key_mgr->Release();
}

void TextService::UnregisterDebugPreservedKey() {
  if (!debug_preserved_key_registered_ || !thread_mgr_) return;
  ITfKeystrokeMgr* key_mgr = nullptr;
  if (SUCCEEDED(
          thread_mgr_->QueryInterface(IID_ITfKeystrokeMgr, reinterpret_cast<void**>(&key_mgr))) &&
      key_mgr) {
    const TF_PRESERVEDKEY key{VK_F10, 0};
    if (FAILED(key_mgr->UnpreserveKey(kDebugWindowPreservedKeyGuid, &key)))
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "preserved_key_unpreserve_failed");
    key_mgr->Release();
  }
  debug_preserved_key_registered_ = false;
}

bool TextService::ShowsInputOrCandidates() const {
  return composition_ || !preedit_kana_.empty() || romaji_.HasPending() ||
         candidate_ui_.IsShowing();
}

bool TextService::ClaimsProofreadKey(ITfContext* context) const {
  // The key belongs to the application while a reading is in progress, with
  // the IME closed or in alphanumeric mode, and in a disabled context.
  return context && ProofreadEnabled() && keyboard_open_ && !alnum_mode_ &&
         !ShowsInputOrCandidates() && !azookey::tsf::IsContextKeyboardDisabled(context);
}

bool TextService::TakesProofreadKey(ITfContext* context, bool input_at_press,
                                    ProofreadPressKey& key) {
  if (key.answer != ProofreadPress::Left && !input_at_press && ClaimsProofreadKey(context))
    return true;
  if (key.answer == ProofreadPress::None) AnswerProofreadPress(key, ProofreadPress::Left);
  return false;
}

void TextService::AnswerProofreadPress(ProofreadPressKey& key, ProofreadPress answer) {
  key.answer = answer;
  if (proofread_press_ends_ == key.ends) proofread_press_ = answer;
}

void TextService::EndProofreadPress(bool released) {
  proofread_press_ = ProofreadPress::None;
  ended_proofread_probe_.reset();
  ++proofread_press_ends_;
  if (released) ++proofread_press_releases_;
}

TextService::ProofreadPressKey TextService::BeginProofreadPressKey(WPARAM key, bool probe,
                                                                   bool replayed) {
  if (replayed) {
    if (key != VK_SPACE) proofread_press_ = ProofreadPress::None;
    return {proofread_press_ends_, proofread_press_releases_, proofread_press_};
  }
  if (key != VK_SPACE) {
    EndProofreadPress();
    return {proofread_press_ends_, proofread_press_releases_, proofread_press_};
  }
  const auto ended = std::exchange(ended_proofread_probe_, std::nullopt);
  // A host that probed this press probes the next one too, with its own message.
  // Where the message time stands still, the next press gets the old answer.
  if (!ended || (probe && std::ranges::find(ended->message_times, KeyMessageTime()) ==
                              ended->message_times.end()))
    return {proofread_press_ends_, proofread_press_releases_, proofread_press_};
  // A key that comes after the end, unless that was its own key up, is still
  // down: its repeats are no new press. A press typed inside the probe is newer.
  if (!probe && !ended->released && proofread_press_ == ProofreadPress::None) {
    proofread_press_ = ended->answer;
    return {proofread_press_ends_, proofread_press_releases_, ended->answer};
  }
  return {proofread_press_ends_ - 1, proofread_press_releases_ - (ended->released ? 1 : 0),
          ended->answer};
}

uint32_t TextService::KeyMessageTime() const noexcept {
#ifdef AZOOKEY_TSF_TESTING
  if (key_message_time_for_test_) return *key_message_time_for_test_;
#endif
  return static_cast<uint32_t>(GetMessageTime());
}

void TextService::NoteProofreadPress(WPARAM key, ProofreadPress answer) {
  if (proofread_press_ == ProofreadPress::None && IsProofreadKey(key, CurrentKeyModifiers()))
    proofread_press_ = answer;
}

ProofreadCapture TextService::CaptureProofreadDocument(ITfContext* context) {
  AZOOKEY_ASSERT_UI_THREAD();
  ProofreadCapture capture;
  // DEV-1532 contract and the AI routes' gate: no text leaves a secure or
  // no-learning context, nor one where external AI is not allowed (scope read
  // failure, unresolved app, a local-zenzai app profile), so it is not read at
  // all. An absent scope property follows the shared AI gate. The Host detects
  // with an external backend only.
  const auto privacy = ResolvePrivacy(context, true);
  capture.secure = privacy.secure;
  capture.learning_allowed = privacy.learning_allowed;
  if (privacy.secure || !privacy.learning_allowed || !privacy.ai.ai || !privacy.ai.external) {
    capture.status = ProofreadCapture::Status::Blocked;
  } else if (auto document = ReadProofreadDocument(context, client_id_)) {
    capture.status = ProofreadCapture::Status::Captured;
    capture.document = std::move(*document);
  }
  RuntimeLog(azookey::logging::RuntimeLogLevel::Info,
             capture.status == ProofreadCapture::Status::Captured  ? "proofread_captured"
             : capture.status == ProofreadCapture::Status::Blocked ? "proofread_blocked"
                                                                   : "proofread_unavailable");
  return capture;
}

namespace {

std::optional<std::string> ProofreadTextToUtf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  // Default flags write U+FFFD for an unpaired surrogate, one UTF-16 unit as
  // the window counted it, so the offsets still match.
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (length <= 0) return std::nullopt;
  std::string result(static_cast<size_t>(length), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                          length, nullptr, nullptr) != length)
    return std::nullopt;
  return result;
}

// The session number and a fixed word: neither the token nor the text.
void LogProofreadSession(std::string_view event, const char* name, std::string_view value,
                         uint64_t session_id) noexcept {
  try {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Info, event,
               {{name, SafeLogText(std::string(value))},
                {"session", static_cast<int64_t>(session_id)},
                {"process_id", static_cast<int64_t>(GetCurrentProcessId())}});
  } catch (...) {
    // Diagnostics are best-effort; the session goes on.
  }
}

HWND ContextWindow(ITfContext* context) {
  ITfContextView* view = nullptr;
  HWND window = nullptr;
  if (SUCCEEDED(context->GetActiveView(&view)) && view) {
    if (FAILED(view->GetWnd(&window))) window = nullptr;
    view->Release();
  }
  return window;
}

// Whether the application of `window` takes the selection a TIP places without
// showing it on the page: Chromium's (Edge, Chrome, Electron). There only a
// composition shows where the range is (proofread-view-spec §2.5).
bool HidesTipSelection(HWND window) {
  const HWND root = window ? GetAncestor(window, GA_ROOT) : nullptr;
  std::array<wchar_t, 32> name{};
  return root && GetClassNameW(root, name.data(), static_cast<int>(name.size())) > 0 &&
         std::wstring_view(name.data()) == L"Chrome_WidgetWin_1";
}

}  // namespace

// Reads the window range again under a read-write lock and selects the
// requested part only when the text is still the one that was checked.
class ProofreadSelectSession final : public ITfEditSession {
 public:
  ProofreadSelectSession(TextService* owner, uint64_t generation, ITfContext* context,
                         ITfRange* range, uint64_t hash, size_t length,
                         ipc::proofread::SelectRequest request, bool may_mark)
      : owner_(owner),
        generation_(generation),
        context_(context),
        range_(range),
        hash_(hash),
        length_(length),
        request_(request),
        may_mark_(may_mark) {
    owner_->AddRef();
  }

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfEditSession) return E_NOINTERFACE;
    *out = static_cast<ITfEditSession*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = static_cast<ULONG>(InterlockedDecrement(&refs_));
    if (!refs) delete this;
    return refs;
  }
  STDMETHODIMP DoEditSession(TfEditCookie cookie) override {
    ipc::proofread::SelectResult result = ipc::proofread::SelectResult::Failed;
    try {
      result = Apply(cookie);
    } catch (...) {
      LogComBoundaryException("ProofreadSelectSession::DoEditSession", E_FAIL);
    }
    Complete(result);
    return result == ipc::proofread::SelectResult::Ok ? S_OK : E_FAIL;
  }

  bool completed() const { return completed_; }
  void Complete(ipc::proofread::SelectResult result) {
    if (completed_) return;
    completed_ = true;
    owner_->CompleteProofreadSelection(generation_, result);
  }

 private:
  ~ProofreadSelectSession() { owner_->Release(); }

  ipc::proofread::SelectResult Apply(TfEditCookie cookie) {
    using ipc::proofread::SelectResult;
    // A queued session may run after the session was replaced or a reading started.
    if (owner_->proofread_generation_ != generation_) return SelectResult::ContextGone;
    if (owner_->composition_ || !owner_->preedit_kana_.empty()) return SelectResult::Failed;
    Microsoft::WRL::ComPtr<ITfRange> reader;
    if (FAILED(range_->Clone(&reader)) || !reader) return SelectResult::ContextGone;
    // One code unit past the window tells a longer text from the checked one.
    std::wstring text;
    std::array<wchar_t, 4096> buffer{};
    while (text.size() <= length_) {
      BOOL empty = FALSE;
      if (FAILED(reader->IsEmpty(cookie, &empty))) return SelectResult::ContextGone;
      if (empty) break;
      ULONG read = 0;
      const ULONG capacity =
          static_cast<ULONG>((std::min)(buffer.size(), length_ + 1 - text.size()));
      if (FAILED(reader->GetText(cookie, TF_TF_MOVESTART, buffer.data(), capacity, &read)) ||
          !read || read > capacity)
        return SelectResult::ContextGone;
      text.append(buffer.data(), read);
    }
    if (text.size() != length_ || ProofreadTextHash(text) != hash_)
      return SelectResult::DocumentChanged;
    if (!IsValidProofreadSelection(text, request_.start, request_.length))
      return SelectResult::InvalidRange;

    Microsoft::WRL::ComPtr<ITfRange> target;
    if (FAILED(range_->Clone(&target)) || !target) return SelectResult::ContextGone;
    const LONG end = static_cast<LONG>(request_.start + request_.length);
    const LONG start = static_cast<LONG>(request_.start);
    LONG shifted = 0;
    if (FAILED(target->Collapse(cookie, TF_ANCHOR_START)) ||
        FAILED(target->ShiftEnd(cookie, end, &shifted, nullptr)) || shifted != end ||
        FAILED(target->ShiftStart(cookie, start, &shifted, nullptr)) || shifted != start)
      return SelectResult::Failed;
    TF_SELECTION selection{};
    selection.range = target.Get();
    selection.style.ase = TF_AE_END;
    selection.style.fInterimChar = FALSE;
    if (FAILED(context_->SetSelection(cookie, 1, &selection))) return SelectResult::Failed;
    owner_->proofread_selection_ = target;
    owner_->DropProofreadLeftRange();
    if (request_.reconvert)
      QueueReconversion(
          cookie, target.Get(),
          text.substr(static_cast<size_t>(request_.start), static_cast<size_t>(request_.length)));
    return SelectResult::Ok;
  }

  // The privacy is read with the selected text, under this lock. A secure
  // context gets the selection only.
  void QueueReconversion(TfEditCookie cookie, ITfRange* target, std::wstring surface) {
    if (surface.empty()) return;
    if (owner_->ResolvePrivacy(context_.Get(), false, cookie).secure) {
      LogReconversion("proofread", "secure");
      return;
    }
    // Model text, already bounded by the codec; kept as text only.
    std::vector<std::wstring> suggestions;
    for (const auto& suggestion : request_.suggestions) {
      auto wide = Utf8ToWide(suggestion);
      if (!wide.empty()) suggestions.push_back(std::move(wide));
    }
    if (may_mark_) owner_->MarkProofreadRange(context_.Get(), target, surface, cookie);
    owner_->QueueProofreadReconversion(generation_, context_.Get(), target, std::move(surface),
                                       std::move(suggestions));
  }

  LONG refs_{1};
  TextService* owner_;
  uint64_t generation_;
  Microsoft::WRL::ComPtr<ITfContext> context_;
  Microsoft::WRL::ComPtr<ITfRange> range_;
  uint64_t hash_;
  size_t length_;
  ipc::proofread::SelectRequest request_;
  bool may_mark_;
  bool completed_{false};
};

void TextService::StartProofreadSession(ITfContext* context) {
  AZOOKEY_ASSERT_UI_THREAD();
  const uint64_t activation = activation_epoch_;
  EndProofreadSession("replaced");
  auto capture = CaptureProofreadDocument(context);
#ifdef AZOOKEY_TSF_TESTING
  proofread_capture_for_test_ = capture;
#endif
  if (activation != activation_epoch_) {
    SecureZeroMemory(capture.document.text.data(), capture.document.text.size() * sizeof(wchar_t));
    return;
  }
  ipc::proofread::DocumentMessage message;
  message.secure = capture.secure;
  message.learning_allowed = capture.learning_allowed;
  const HWND window = ContextWindow(context);
  message.window = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(window));
  if (capture.status == ProofreadCapture::Status::Captured) {
    auto text = ProofreadTextToUtf8(capture.document.text);
    if (text && !text->empty() && text->size() <= ipc::kMaxAnomalyTextBytes) {
      message.status = ipc::proofread::DocumentStatus::Captured;
      message.text = std::move(*text);
    }
  } else if (capture.status == ProofreadCapture::Status::Blocked) {
    message.status = ipc::proofread::DocumentStatus::Blocked;
  }

  const auto token = ipc::proofread::GenerateSessionToken();
  if (!token) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "proofread_session_token_failed");
    return;
  }
  ProofreadSessionServer::Options options;
#ifdef AZOOKEY_TSF_TESTING
  options.verifier = g_proofread_client_verifier_for_test;
  if (g_proofread_idle_timeout_for_test) options.idle_timeout = *g_proofread_idle_timeout_for_test;
#endif
  auto server = std::make_unique<ProofreadSessionServer>();
  const uint64_t session_id = ++proofread_generation_;
  const bool started = server->Start(
      *token, ipc::proofread::BuildDocumentMessage(message),
      {this, session_id, &TextService::OnProofreadSelect, &TextService::OnProofreadEnd}, options);
  // Only the server keeps the text, until it is sent.
  SecureZeroMemory(message.text.data(), message.text.size());
  const auto length = capture.document.text.size();
  const auto hash = ProofreadTextHash(capture.document.text);
  SecureZeroMemory(capture.document.text.data(), capture.document.text.size() * sizeof(wchar_t));
  if (!started) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "proofread_session_start_failed");
    return;
  }
  // Everything a select needs is in place before the settings app can ask for it.
  proofread_session_ = std::move(server);
  if (message.status == ipc::proofread::DocumentStatus::Captured) {
    proofread_context_ = context;
    proofread_range_ = std::move(capture.document.range);
    proofread_hash_ = hash;
    proofread_length_ = length;
  }
  LogProofreadSession("proofread_launch", "stage", "requested", session_id);
  if (const HRESULT launch_hr = proofread_launcher_.Request(
          session_id, *token, &TextService::OnProofreadLaunchFailed, this);
      FAILED(launch_hr)) {
    EndProofreadSession("launch_failed");
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "proofread_settings_launch_failed",
               {{"session", static_cast<int64_t>(session_id)},
                {"process_id", static_cast<int64_t>(GetCurrentProcessId())},
                {"hr", static_cast<int64_t>(launch_hr)}});
  }
}

void TextService::EndProofreadSession(std::string_view reason) {
  const uint64_t session_id = proofread_generation_++;
  proofread_launcher_.CancelPending();
  // Moved out first: this may run inside the server's own end callback.
  auto session = std::move(proofread_session_);
  if (session) {
    session->Stop();
    LogProofreadSession("proofread_session_end", "reason", reason, session_id);
  }
  pending_proofread_reconversion_.reset();
  EndProofreadMark();
  proofread_context_.Reset();
  proofread_range_.Reset();
  proofread_hash_ = 0;
  proofread_length_ = 0;
}

bool TextService::OnProofreadSelect(void* context, uint64_t session_id,
                                    ipc::proofread::SelectRequest request) noexcept {
  auto* self = static_cast<TextService*>(context);
  if (!self->proofread_session_ || session_id != self->proofread_generation_) {
    LogProofreadSession("proofread_select", "result", "session_lost", session_id);
    return false;
  }
  try {
    self->ApplyProofreadSelection(request);
  } catch (...) {
    LogComBoundaryException("TextService::OnProofreadSelect", E_FAIL);
    // Without an answer the settings app waits for its own timeout.
    if (self->proofread_session_ && session_id == self->proofread_generation_)
      self->proofread_session_->CompleteSelection(ipc::proofread::SelectResult::Failed);
  }
  return true;
}

void TextService::OnProofreadEnd(void* context, uint64_t session_id) noexcept {
  auto* self = static_cast<TextService*>(context);
  if (session_id == self->proofread_generation_) self->EndProofreadSession("server_end");
}

void TextService::OnProofreadLaunchFailed(void* context, uint64_t session_id) noexcept {
  auto* self = static_cast<TextService*>(context);
  if (session_id == self->proofread_generation_) self->EndProofreadSession("launch_failed");
}

void TextService::ApplyProofreadSelection(ipc::proofread::SelectRequest request) {
  AZOOKEY_ASSERT_UI_THREAD();
  using ipc::proofread::SelectResult;
  // A newer select replaces the candidates an earlier one queued, whatever it answers.
  pending_proofread_reconversion_.reset();
  // Chromium garbles the text when one composition ends and the next starts
  // under the same lock, so the last mark ends in a session of its own, and
  // this select goes without one while any end is still to come.
  const bool replacement_queued = reconversion_select_pending_;
  if (proofread_mark_) ClearReconversionState();
  if (proofread_mark_ending_ && proofread_mark_ending_->standing())  // Its session may be lost.
    (void)TipRangeComposition::RequestEnd(proofread_mark_ending_, client_id_, TF_ES_ASYNCDONTCARE);
  if (proofread_mark_ending_ && !proofread_mark_ending_->standing()) proofread_mark_ending_.reset();
  const bool may_mark = !proofread_mark_ && !proofread_mark_ending_ && !replacement_queued;
  const uint64_t generation = proofread_generation_;
  if (!proofread_context_ || !proofread_range_) {
    CompleteProofreadSelection(generation, SelectResult::ContextGone);
    return;
  }
  if (request.start > proofread_length_ || request.length > proofread_length_ - request.start) {
    CompleteProofreadSelection(generation, SelectResult::InvalidRange);
    return;
  }
  // Moving the selection would cut a reading the user is typing.
  if (composition_ || !preedit_kana_.empty()) {
    CompleteProofreadSelection(generation, SelectResult::Failed);
    return;
  }
  auto* session =
      new ProofreadSelectSession(this, generation, proofread_context_.Get(), proofread_range_.Get(),
                                 proofread_hash_, proofread_length_, request, may_mark);
  Microsoft::WRL::ComPtr<ITfEditSession> owner;
  owner.Attach(session);
  HRESULT session_hr = E_FAIL;
  const HRESULT hr = proofread_context_->RequestEditSession(
      client_id_, session, TF_ES_ASYNC | TF_ES_READWRITE, &session_hr);
  // A queued session answers when it runs; one that never ran answers now.
  if (!session->completed() && (FAILED(hr) || session_hr != TF_S_ASYNC))
    session->Complete(SelectResult::ContextGone);
}

void TextService::CompleteProofreadSelection(uint64_t generation,
                                             ipc::proofread::SelectResult result) {
  LogProofreadSession("proofread_select", "result", ipc::proofread::SelectResultName(result),
                      generation);
#ifdef AZOOKEY_TSF_TESTING
  if (generation == proofread_generation_) last_proofread_select_result_for_test_ = result;
#endif
  if (generation != proofread_generation_ || !proofread_session_) return;
  proofread_session_->CompleteSelection(result);
}

void TextService::MarkProofreadRange(ITfContext* context, ITfRange* range,
                                     const std::wstring& surface, TfEditCookie cookie) {
  // A choice made while the select session was queued may still write.
  if (reconversion_select_pending_) return;
  // Only a range that gets candidates is marked (§2.6).
  if (proofread_mark_ || surface.size() > kMaxReconversionUnits || !ContainsJapanese(surface) ||
      !HidesTipSelection(ContextWindow(context)))
    return;
  // A list still open belongs to the selection before this one. Closed later,
  // by the selection change this session reports, it would take the mark along.
  ClearReconversionState();
  auto mark = std::make_shared<TipRangeComposition>(TipRangeComposition::Leave::CaretAtEnd,
                                                    "proofread_mark");
  // Without a composition the candidates open all the same.
  if (FAILED(mark->Start(context, range, cookie))) return;
  proofread_mark_ = mark;
  proofread_mark_text_ = surface;
  proofread_mark_epoch_ = proofread_release_epoch_;
  EnsureDisplayAttributeAtoms();
  if (FAILED(mark->Underline(cookie, static_cast<LONG>(surface.size()), display_attribute_atoms_)))
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "proofread_mark_display_attribute_failed");
}

void TextService::EndProofreadMark() {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!proofread_mark_) return;
  // Candidates not opened yet would come without the mark they belong to.
  pending_proofread_reconversion_.reset();
  // Moved out first: ending it reports a selection change, which comes back here.
  const auto mark = std::exchange(proofread_mark_, nullptr);
  std::function<void(HRESULT, TfEditCookie)> ended;
  try {
    if (proofread_selection_) {
      AddRef();
      std::shared_ptr<TextService> owner(this, [](TextService* service) { service->Release(); });
      ended = [owner, range = proofread_selection_, release_epoch = proofread_mark_epoch_,
               lifecycle_epoch = lifecycle_epoch_](HRESULT hr, TfEditCookie cookie) {
        // E_ABORT: ended with the text as it was, not by the application. A
        // session run only after a focus change brings nothing back.
        if (hr != E_ABORT || owner->proofread_selection_ != range ||
            release_epoch != owner->proofread_release_epoch_)
          return;
        Microsoft::WRL::ComPtr<ITfContext> context;
        if (FAILED(range->GetContext(&context)) || !context) return;
        TF_SELECTION selection{};
        ULONG fetched = 0;
        const HRESULT read_hr =
            context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &fetched);
        Microsoft::WRL::ComPtr<ITfRange> selected;
        selected.Attach(selection.range);
        if (FAILED(read_hr) || fetched != 1 || !IsCaretAtEnd(selected.Get(), range.Get(), cookie))
          return;
        owner->proofread_left_range_ = range;
        if (lifecycle_epoch == owner->lifecycle_epoch_)
          owner->recent_character_form_commit_ =
              CharacterFormEditSession::RecentCommitOver(context.Get(), range.Get(), cookie);
      };
    }
  } catch (...) {
    // Only what the caret stands for is lost; the mark still ends.
    LogComBoundaryException("TextService::EndProofreadMark", E_OUTOFMEMORY);
  }
  const HRESULT hr =
      TipRangeComposition::RequestEnd(mark, client_id_, TF_ES_ASYNCDONTCARE, std::move(ended));
  if (hr == TF_S_ASYNC)
    proofread_mark_ending_ = mark;
  else if (FAILED(hr) && mark->standing())
    proofread_mark_ = mark;  // The next key or focus change tries again.
}

bool TextService::ProofreadMarkStands(ITfContext* context) const {
  const auto stands = [&](const std::shared_ptr<TipRangeComposition>& mark) {
    return mark && mark->alive() && SameComIdentity(mark->context(), context);
  };
  return stands(proofread_mark_) || stands(proofread_mark_ending_);
}

bool TextService::AwaitsProofreadMarkEnd(ITfContext* context) {
  if (!proofread_mark_ && ProofreadMarkStands(context)) {
    // Its session may be lost.
    proofread_mark_ = std::exchange(proofread_mark_ending_, nullptr);
    EndProofreadMark();
  }
  return ProofreadMarkStands(context);
}

void TextService::DropProofreadLeftRange() {
  proofread_left_range_.Reset();
  if (recent_character_form_commit_ && recent_character_form_commit_->from_mark)
    recent_character_form_commit_.reset();
}

void TextService::ReleaseProofreadRange() {
  EndProofreadMark();
  ++proofread_release_epoch_;
  DropProofreadLeftRange();
}

std::shared_ptr<TipRangeComposition> TextService::EndAwaitedProofreadMarkBeforeKey(
    ITfContext* context, WPARAM key, LPARAM key_data) {
  if (!proofread_mark_ || reconversion_list_ || IsModifierOnlyKey(key)) return nullptr;
  // Convert asks for the candidates already on their way.
  if (key == VK_CONVERT && CurrentKeyModifiers() == 0) return nullptr;
  return ClearReconversionBeforeKey(context, key, key_data);
}

std::shared_ptr<TipRangeComposition> TextService::ClearReconversionBeforeKey(ITfContext* context,
                                                                             WPARAM key,
                                                                             LPARAM key_data) {
  auto kept = proofread_mark_;
  if (!WrapsProofreadMark(context, key, key_data)) kept.reset();
  // The application may have ended or replaced it while the selection was read.
  // The key is then still the wrap's, which finds no mark and writes nothing.
  const bool stands = kept && proofread_mark_ == kept;
  if (stands) pending_proofread_reconversion_.reset();
  ClearReconversionState(/*keep_mark=*/stands);
  return kept;
}

bool TextService::WrapsProofreadMark(ITfContext* context, WPARAM key, LPARAM key_data) {
  // A mark still to end is waited for, not wrapped in.
  if (!proofread_mark_ || !proofread_mark_->alive() || proofread_mark_->end_requested() ||
      !SameComIdentity(proofread_mark_->context(), context))
    return false;
  const uint32_t modifiers = CurrentKeyModifiers();
  if (!keyboard_open_ || alnum_mode_ || committing_ || HasSystemModifier(modifiers) ||
      UnicodeInputActive() || HasCompositionInput())
    return false;
  // A space still to insert goes before the key, and would replace the range.
  if (full_width_space_context_) return false;
  const auto settings = local_settings_.Snapshot();
  if (!settings.pairing.wrap_selection || !PairsBracketsHere(settings)) return false;
  // As both key callbacks look the key up once the candidate list is closed.
  const auto kana_key =
      LookupKanaKey(key, key_data, modifiers, KanaInputStyleForKey(/*next_input=*/false));
  const auto kana = kana_key ? std::optional(kana_key->kana) : std::nullopt;
  // The emoji search goes before the brackets.
  bool emoji = false;
  BOOL eaten = FALSE;
  (void)HandleEmojiKey(context, key, key_data, &eaten, /*test_only=*/true, emoji, kana);
  const auto raw = BracketCharacter(key, key_data, kana);
  if (emoji || !raw) return false;
  core::EditContextHint selected;
  selected.selection_collapsed = false;
  if (core::EvaluateBracketInput(BracketCodepoint(*raw, settings.input_mode),
                                 settings.input_mode != core::BracketInputMode::Hiragana, selected,
                                 settings.pairing, settings.Table())
          .type != core::BracketPairingActionType::kWrapSelection)
    return false;
  // Held here: what comes in before the lock may let go of the member.
  const auto placed = proofread_selection_;
  return !BracketEditSession::SelectionLeft(context, client_id_, placed.Get());
}

void TextService::QueueProofreadReconversion(uint64_t generation, ITfContext* context,
                                             ITfRange* range, std::wstring surface,
                                             std::vector<std::wstring> suggestions) {
  pending_proofread_reconversion_ = PendingProofreadReconversion{
      generation, context, range, std::move(surface), std::move(suggestions)};
  candidate_ui_.PostCandidatesReady();
}

void TextService::RunPendingProofreadReconversion() {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!pending_proofread_reconversion_) return;
  auto pending = std::move(*pending_proofread_reconversion_);
  pending_proofread_reconversion_.reset();
  if (pending.generation != proofread_generation_) {
    LogReconversion("proofread", "stale_session");
    EndProofreadMark();
    return;
  }
  // The candidate UI follows the focused context's caret. The settings app
  // gives the window the foreground before select, but focus may come later.
  if (!SameComIdentity(pending.context.Get(), text_edit_context_)) {
    LogReconversion("proofread", "not_focused_context");
    EndProofreadMark();
    return;
  }
  // Rechecks a reading in progress, the privacy, and that the selection still
  // holds the same text.
  const HRESULT hr = StartSelectionReconversion(
      pending.context.Get(), &pending.surface, pending.range.Get(), std::move(pending.suggestions));
  LogReconversion("proofread", hr == S_OK ? "started" : "not_started", hr);
  if (hr != S_OK) EndProofreadMark();
}

bool TextService::ReconversionHostUnavailable() {
  // The reconnect after the TIP dropped the connection itself is waited for.
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return IpcHostUnavailable() && !ipc_reconnect_after_own_drop_;
}

HRESULT TextService::ApplyClientAction(ITfContext* context, const core::ClientAction& action,
                                       bool& preedit_update_needed, bool& commit_pending,
                                       std::optional<CommitExposure>* exposure) {
  if (const auto* replace = std::get_if<core::ReplaceMarkedText>(&action)) {
    core_marked_surface_ = replace->text;
    preedit_update_needed = true;
  } else if (std::holds_alternative<core::CancelMarkedText>(action)) {
    core_marked_surface_.clear();
    english_raw_romaji_.clear();
    live_display_reading_.clear();
    live_display_surface_.clear();
    live_display_segments_.clear();
    live_display_auto_punctuation_ = false;
    live_carries_.clear();
    CancelPendingQueriesForLifecycle();
    preedit_update_needed = true;
  } else if (std::holds_alternative<core::HideCandidateWindow>(action)) {
    candidate_ui_.EndUI();
    // Leaving Selecting for the reading (typing or Backspace; Esc now cancels
    // the input). A previously displayed live surface must not override the
    // next Enter commit after that transition.
    if (input_state_.kind() == core::InputStateKind::Composing && !live_display_surface_.empty()) {
      live_display_reading_.clear();
      live_display_surface_.clear();
      live_display_segments_.clear();
      live_display_auto_punctuation_ = false;
    }
    preedit_update_needed = true;
  } else if (const auto* show = std::get_if<core::ShowCandidateWindow>(&action)) {
    // The TIP snapshot retains IPC metadata; InputState owns the logical
    // candidate list and selected index. Both are captured at the same point.
    shown_candidates_ = core_cached_metadata_;
    closed_selection_reading_.reset();
    if (shown_candidates_.size() != show->candidates.size()) return E_UNEXPECTED;
    for (size_t i = 0; i < shown_candidates_.size(); ++i)
      if (shown_candidates_[i].field.surface != show->candidates[i].surface) return E_UNEXPECTED;
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      candidate_window_show_pending_ = false;
    }
    selected_candidate_idx_ = static_cast<int>(show->selected_index);
    const auto items = BuildCandidateViews(shown_candidates_);
    if (items.empty()) return S_OK;
    const HRESULT hr =
        candidate_ui_.BeginUI(thread_mgr_, CompositionAnchorRect(), items, selected_candidate_idx_);
    if (FAILED(hr)) return hr;
    preedit_update_needed = true;
  } else if (const auto* selection = std::get_if<core::UpdateCandidateSelection>(&action)) {
    const int index = static_cast<int>(selection->index);
    const HRESULT hr = candidate_ui_.MoveSelection(index - selected_candidate_idx_);
    if (FAILED(hr)) return hr;
    selected_candidate_idx_ = index;
    preedit_update_needed = true;
  } else if (const auto* query = std::get_if<core::QueryCandidates>(&action)) {
    if (live_display_reading_ != query->reading) {
      live_display_reading_.clear();
      live_display_surface_.clear();
      live_display_segments_.clear();
      live_display_auto_punctuation_ = false;
    }
    core_cached_metadata_.clear();
    // Space on standalone punctuation sends no query, so nothing else makes the
    // answers of the earlier ones stale before the fixed candidates are read
    // (DEV-2628).
    const bool fixed_window = query->for_window && query->remaining_reading.empty() &&
                              IsStandalonePunctuation(query->reading);
    if (fixed_window) CancelOutstandingQueries();
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      candidates_ = IsStandalonePunctuation(query->reading)
                        ? BuildTipCandidates(query->reading, {}, false, false)
                        : std::vector<TipCandidate>{};
      candidates_query_token_ = 0;
      // PostQueryCandidates starts the wait with the window query.
      candidate_window_show_pending_ = false;
    }
    if (fixed_window) RunBeforeCandidateQueryHook();
    if (!query->remaining_reading.empty()) {
      // Segment-editing-spec §5.1: a resize asks for the first segment's list
      // with the remaining reading. Standalone punctuation needs no Host; its
      // fixed candidates answer once the actions are applied, and the query of
      // the previous end is cancelled as a new query would.
      if (!IsStandalonePunctuation(query->reading)) {
        (void)PostQueryCandidates(context, query->reading, /*live=*/false, {},
                                  query->remaining_reading);
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        segment_query_ = SegmentQuery{ipc_pending_query_token_, query->reading};
      } else {
        segment_query_.reset();
        CancelOutstandingQueries();
      }
    } else if (!IsStandalonePunctuation(query->reading)) {
      // The window query asks for the full list (live = false): typo
      // suggestions, English candidates and the n-best (DEV-1653).
      // The prediction of this reading asks with the same context (DEV-1818).
      if (input_state_.live_conversion() && !query->for_window)
        prediction_left_context_ = PostQueryLiveConversion(context, query->reading);
      else
        prediction_left_context_ = PostQueryCandidates(context, query->reading, !query->for_window);
    }
  } else if (std::holds_alternative<core::PlayBeep>(action)) {
    PlayBeep();
  } else if (std::holds_alternative<core::ToggleDebugWindow>(action)) {
    ToggleDebugWindow();
  } else if (std::holds_alternative<core::ForgetLastCommit>(action)) {
    ForgetLastCommit(context);
  } else if (std::holds_alternative<core::CommitMarkedText>(action)) {
    commit_readings_.clear();
    pending_commit_observation_.reset();
    commit_pending = true;
  } else if (const auto* observe = std::get_if<core::ObserveCommit>(&action)) {
    // Preserve the source and alternatives from the displayed TIP snapshot.
    // InputState deliberately carries only the pure reading/surface decision.
    const size_t commit_index = core_commit_selected_index_.value_or(
        selected_candidate_idx_ >= 0 ? static_cast<size_t>(selected_candidate_idx_) : 0);
    if (commit_index < shown_candidates_.size()) {
      const auto& chosen = shown_candidates_[commit_index];
      if (chosen.field.surface == observe->surface) commit_readings_ = {{chosen.field, {}}};
      if (chosen.field.surface == observe->surface && !chosen.local &&
          chosen.field.source != "symbol" && chosen.field.source != "emoji" &&
          chosen.field.source != "llm" && chosen.field.source != "privacy-fallback" &&
          chosen.field.source != "fallback") {
        const auto privacy = ResolvePrivacy(context, false);
        pending_commit_observation_ =
            PendingCommitObservation{ObservedReading(observe->reading, chosen.field),
                                     chosen.field,
                                     HostCandidateFields(shown_candidates_),
                                     {},
                                     privacy.secure,
                                     privacy.learning_allowed && batch_learning_allowed_};
        if (!privacy.secure && pending_commit_observation_->learning_allowed && exposure)
          pending_commit_observation_->exposure = std::move(*exposure);
      }
    } else if (shown_candidates_.empty()) {
      // Spec §3.5.1: a punctuation mark committed the first candidate without a window.
      ObservePunctuationConversion(context, *observe);
    }
  }
  return S_OK;
}

HRESULT TextService::ApplyInputStateResult(ITfContext* context, core::HandleResult result) {
  if (std::any_of(result.actions.begin(), result.actions.end(), [](const auto& action) {
        return std::holds_alternative<core::CommitFirstSegment>(action);
      }))
    return ApplyPartialCommitResult(context, std::move(result));
  auto previous_state = input_state_;
  auto previous_kana = preedit_kana_;
  auto previous_romaji = romaji_;
  auto previous_marked = core_marked_surface_;
  auto previous_live_reading = live_display_reading_;
  auto previous_live_surface = live_display_surface_;
  auto previous_live_segments = live_display_segments_;
  const bool previous_live_auto_punctuation = live_display_auto_punctuation_;
  auto previous_carries = live_carries_;
  auto previous_metadata = core_cached_metadata_;
  auto previous_shown = shown_candidates_;
  const int previous_selected = selected_candidate_idx_;
  const bool was_showing = candidate_ui_.IsShowing();
  std::optional<CommitExposure> exposure;
  if (std::any_of(result.actions.begin(), result.actions.end(), [](const auto& action) {
        return std::holds_alternative<core::ObserveCommit>(action);
      })) {
    const auto index = core_commit_selected_index_.value_or(
        selected_candidate_idx_ >= 0 ? static_cast<size_t>(selected_candidate_idx_) : 0);
    exposure = CaptureCommitExposure(index);
  }
  const bool was_resizing =
      previous_state.kind() == core::InputStateKind::Selecting && previous_state.resizing_segment();
  bool preedit_was_updated = false;
  auto rollback = [&]() {
    input_state_ = std::move(previous_state);
    preedit_kana_ = std::move(previous_kana);
    romaji_ = std::move(previous_romaji);
    core_marked_surface_ = std::move(previous_marked);
    live_display_reading_ = std::move(previous_live_reading);
    live_display_surface_ = std::move(previous_live_surface);
    live_display_segments_ = std::move(previous_live_segments);
    live_display_auto_punctuation_ = previous_live_auto_punctuation;
    live_carries_ = std::move(previous_carries);
    core_cached_metadata_ = std::move(previous_metadata);
    shown_candidates_ = std::move(previous_shown);
    selected_candidate_idx_ = previous_selected;
    core_action_in_progress_ = false;
    try {
      if (was_showing && !shown_candidates_.empty()) {
        candidate_ui_.BeginUI(thread_mgr_, CompositionAnchorRect(),
                              BuildCandidateViews(shown_candidates_), previous_selected);
      } else {
        candidate_ui_.EndUI();
      }
      if (preedit_was_updated && context) RequestPreeditUpdate(context);
    } catch (...) {
      // Logical rollback must survive a second allocation failure in TSF UI.
    }
  };
  try {
    // A result can commit and then open new marked text (Ctrl+Shift+U from a
    // reading, or a non-hex key ending Unicode input). The commit and its
    // ObserveCommit are applied first; the later actions describe the marked
    // text after the commit and must not overwrite what gets committed.
    std::vector<core::ClientAction> post_commit_actions;
    {
      auto split = std::find_if(result.actions.begin(), result.actions.end(), [](const auto& a) {
        return std::holds_alternative<core::CommitMarkedText>(a);
      });
      if (split != result.actions.end()) ++split;
      while (split != result.actions.end() && std::holds_alternative<core::ObserveCommit>(*split))
        ++split;
      post_commit_actions.assign(std::make_move_iterator(split),
                                 std::make_move_iterator(result.actions.end()));
      result.actions.erase(split, result.actions.end());
    }
    // Spec §3.5.1: a punctuation mark commit writes the mark after the observed
    // candidate. The character-form cycle of that commit would rewrite the mark
    // too, so it is not offered.
    bool commits_typed_mark = false;
    // The mark joins the reading a commit undo puts back (commit-undo-spec §5).
    std::optional<std::string> typed_mark = std::string{};
    {
      const core::ReplaceMarkedText* replaced = nullptr;
      const core::ObserveCommit* observed = nullptr;
      for (const auto& action : result.actions) {
        if (const auto* replace = std::get_if<core::ReplaceMarkedText>(&action)) replaced = replace;
        if (const auto* observe = std::get_if<core::ObserveCommit>(&action)) observed = observe;
      }
      // A resized first segment commits the remaining reading after its
      // candidate (segment-editing-spec §4); the reading already holds it
      // (commit-undo-spec §8).
      const std::string shown =
          observed ? observed->surface +
                         (was_resizing ? previous_state.RemainingReading() : std::string{})
                   : std::string{};
      commits_typed_mark = replaced && observed && replaced->text != shown;
      if (commits_typed_mark)
        typed_mark = replaced->text.starts_with(shown)
                         ? std::optional(replaced->text.substr(shown.size()))
                         : std::nullopt;
    }
    input_state_ = std::move(result.next);
    core_action_in_progress_ = true;
    // Segment-editing-spec §4: the whole reading's list returns without a
    // query when the segment grows back to it, so its metadata is kept from the
    // start of the resize, and the first segment's query is dropped.
    if (input_state_.kind() == core::InputStateKind::Selecting) {
      if (!was_resizing && input_state_.resizing_segment()) {
        whole_reading_candidates_ = shown_candidates_;
      } else if (was_resizing && !input_state_.resizing_segment()) {
        CancelSegmentQuery();
        core_cached_metadata_ = whole_reading_candidates_;
      }
    }
    // DEV-1806: a new input has no live answer yet. Whatever an earlier input
    // left behind (a path that ended it without clearing) is not shown for it.
    if (previous_state.kind() == core::InputStateKind::Idle &&
        input_state_.kind() != core::InputStateKind::Idle) {
      live_display_reading_.clear();
      live_display_surface_.clear();
      live_display_segments_.clear();
      live_display_auto_punctuation_ = false;
      live_carries_.clear();
    }
    bool preedit_update_needed = false;
    bool commit_pending = false;
    HRESULT hr = S_OK;
    for (const auto& action : result.actions) {
      if (std::holds_alternative<core::QueryCandidates>(action)) continue;
      hr = ApplyClientAction(context, action, preedit_update_needed, commit_pending, &exposure);
      if (FAILED(hr)) break;
    }
    if (SUCCEEDED(hr) && preedit_update_needed && !commit_pending) {
      const HRESULT update_hr = RequestPreeditUpdate(context);
      preedit_was_updated = SUCCEEDED(update_hr);
      // Keep the existing async edit-session contract: only allocation failure
      // can roll the logical key transition back synchronously.
      if (update_hr == E_OUTOFMEMORY) hr = update_hr;
    }
    if (SUCCEEDED(hr)) {
      for (const auto& action : result.actions) {
        if (!std::holds_alternative<core::QueryCandidates>(action)) continue;
        hr = ApplyClientAction(context, action, preedit_update_needed, commit_pending);
        if (FAILED(hr)) break;
      }
    }
    if (SUCCEEDED(hr) && commit_pending) {
      bool omit_carried_reading = false;
      const bool was_composing = previous_state.kind() == core::InputStateKind::Composing ||
                                 previous_state.kind() == core::InputStateKind::Previewing;
      if (was_composing && live_display_reading_ == core_marked_surface_ &&
          !live_display_surface_.empty() && previous_marked == live_display_surface_) {
        core_marked_surface_ = live_display_surface_;
        AdoptLiveCommitObservation(context);
      } else if (was_composing &&
                 (previous_marked == previous_state.Reading() ||
                  (previous_marked == live_display_surface_ &&
                   live_display_reading_ == previous_state.Reading())) &&
                 std::none_of(result.actions.begin(), result.actions.end(), [](const auto& a) {
                   return std::holds_alternative<core::ObserveCommit>(a);
                 })) {
        // DEV-1806: the reading is committed as is (a candidate commit
        // observes its own surface) while the preedit showed it through
        // LiveShownSurface, or as an answer whose pending romaji the commit
        // has just flushed; that shown text is what gets committed.
        if (auto shown = ShownTextToCommit(previous_state.Reading(), core_marked_surface_)) {
          omit_carried_reading = shown->omit_reading;
          core_marked_surface_ = std::move(shown->surface);
          if (shown->answered) AdoptLiveCommitObservation(context);
        }
      }
      // A queued query is dropped and an in-flight one cancelled even when no
      // worker has started yet (the existing M10 commit contract). The text is
      // final, so no idle expiry may post another request for it.
      punctuation_timer_.CancelAll();
      {
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        bool need_notify = false;
        ipc_has_request_ = false;
        if (ipc_inflight_id_ != 0) {
          ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                                     false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
          ipc_inflight_window_query_id_ = 0;
          need_notify = true;
        }
        ++ipc_pending_id_;
        TrimIpcSendQueueLocked();
        if (need_notify) ipc_cv_.notify_one();
      }
      {
        std::lock_guard<std::mutex> lock(candidates_mtx_);
        candidates_.clear();
        candidate_window_show_pending_ = false;
      }
      commit_surface_ = core_marked_surface_;
      committing_ = true;
      SetCommitContext(context);
      auto final_romaji = previous_state.pending_romaji();
      const std::string recent_reading = previous_state.confirmed_kana() + final_romaji.Flush();
      if (commit_readings_.empty() && was_composing) {
        // Flushing pending romaji can commit the reading itself instead of
        // the displayed live answer. Its segments no longer describe the text.
        if (commit_surface_ == recent_reading) {
          commit_readings_.push_back(PlainReading(commit_surface_, recent_reading));
        } else if (!omit_carried_reading) {
          commit_readings_ = LiveReadings(live_display_segments_, commit_surface_, recent_reading,
                                          live_display_auto_punctuation_);
        }
      } else if (!commit_readings_.empty() && typed_mark) {
        commit_readings_.back().suffix =
            (was_resizing ? previous_state.RemainingReading() : std::string{}) + *typed_mark;
      }
      const std::string committed_surface = commit_surface_;
      const std::string raw_romaji = english_raw_romaji_;
      // commit-undo-spec §4.1: a commit that goes on into more marked text (a
      // key typed while Selecting, Ctrl+Shift+U) and Unicode input are not undone.
      const bool records_undo =
          post_commit_actions.empty() && typed_mark &&
          (was_composing || previous_state.kind() == core::InputStateKind::Selecting);
      PrepareTypoCommit(recent_reading);
      // Ending the composition may run the lifecycle cleanup, which resets
      // input_state_; the post-commit marked text belongs to this state.
      const core::InputState state_after_commit = input_state_;
      hr = RequestCommitEditSession(context);
      if (SUCCEEDED(hr)) {
        recent_character_form_commit_ =
            commits_typed_mark ? std::nullopt
                               : CharacterFormEditSession::CaptureRecentCommit(
                                     context, client_id_, recent_reading, committed_surface);
        core_marked_surface_.clear();
        live_display_reading_.clear();
        live_display_surface_.clear();
        live_display_segments_.clear();
        live_display_auto_punctuation_ = false;
        live_carries_.clear();
        shown_candidates_.clear();
        selected_candidate_idx_ = 0;
        preedit_kana_.clear();
        romaji_.Reset();
        ClearBatchState();
        if (!post_commit_actions.empty()) {
          input_state_ = state_after_commit;
          core_input_active_ = true;
          ApplyPostCommitActions(context, post_commit_actions);
        } else if (records_undo) {
          RecordCommitUndoTarget(context, recent_reading + *typed_mark, committed_surface,
                                 raw_romaji);
        }
      } else {
        if (!committing_) {
          commit_surface_.clear();
          pending_commit_observation_.reset();
        }
        // The post-commit marked text (e.g. "U+") was never shown, so the
        // state it belongs to must not survive the failed commit.
        if (!post_commit_actions.empty()) input_state_ = input_state_.Reset();
      }
      if (hr != E_OUTOFMEMORY) hr = S_OK;
    }
    if (hr == E_OUTOFMEMORY || FAILED(hr)) {
      rollback();
      return hr;
    }
    if (previous_state.kind() != input_state_.kind())
      debug_window_.RecordTransition(
          {InputStateKindName(previous_state.kind()), InputStateKindName(input_state_.kind())});
    if (!commit_pending) {
      preedit_kana_ = input_state_.confirmed_kana();
      romaji_ = input_state_.pending_romaji();
      selected_candidate_idx_ = static_cast<int>(input_state_.selected_index());
      if (input_state_.kind() != core::InputStateKind::Selecting) {
        shown_candidates_.clear();
        closed_selection_reading_.reset();
      }
    }
    // Standalone punctuation never asks the Host: the fixed local candidates the
    // QueryCandidates action stored answer the window query at once.
    if (input_state_.awaiting_candidates() && IsStandalonePunctuation(input_state_.Reading())) {
      core_action_in_progress_ = false;
      return ApplyInputStateResult(context,
                                   input_state_.HandleCandidatesArrived(CoreCandidatesFromCache()));
    }
    if (input_state_.awaiting_candidates() && IpcHostUnavailable()) {
      core_action_in_progress_ = false;
      return OpenLocalCandidateWindow(context);
    }
    // Segment-editing-spec §5.2: the first segment's wait ends the same way
    // without a Host, and at once for a reading of punctuation alone.
    if (AwaitingSegmentCandidates()) {
      if (IsStandalonePunctuation(input_state_.FirstSegmentReading()) || IpcHostUnavailable()) {
        core_action_in_progress_ = false;
        return OpenLocalSegmentCandidates(context);
      }
    } else {
      segment_query_.reset();
    }
    core_action_in_progress_ = false;
    try {
      RefreshPrediction(context);
    } catch (...) {
      ClearPrediction();  // Prediction is best-effort; never roll back a typed key.
    }
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::ApplyInputStateResult", E_OUTOFMEMORY);
    rollback();
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::ApplyInputStateResult", E_FAIL);
    rollback();
    return E_FAIL;
  }
}

std::string TextService::CurrentPreeditSurface() const {
  return preedit_kana_ + romaji_.PreviewPending();
}

bool TextService::StateLog::Admit(std::string payload, Clock::time_point now) {
  secure = false;
  if (payload == previous) return false;
  ++seq;
  while (!writes.empty() && now - writes.front() >= std::chrono::seconds(1)) writes.pop_front();
  if (writes.size() >= 20) {
    ++dropped;
    return false;
  }
  writes.push_back(now);
  previous = std::move(payload);
  return true;
}

void TextService::LogState(ITfContext* context, std::optional<TfEditCookie> cookie,
                           std::optional<StateLog::Clock::time_point> now) noexcept try {
  if (!state_log_ || state_log_->busy) return;
  auto& log = *state_log_;
  log.busy = true;
  struct Reset {
    bool& busy;
    ~Reset() { busy = false; }
  } reset{log.busy};

  Microsoft::WRL::ComPtr<ITfContext> focused;
  if (thread_mgr_) {
    Microsoft::WRL::ComPtr<ITfDocumentMgr> document;
    if (FAILED(thread_mgr_->GetFocus(&document)) || !document ||
        FAILED(document->GetTop(&focused)) || !focused ||
        (context && !SameComIdentity(context, focused.Get())))
      return;
    context = focused.Get();
  } else if (!context) {
    context = text_edit_context_ ? text_edit_context_ : active_context_;
  }
  if (!context) return;
  if (!cookie && log.edit && SameComIdentity(context, log.edit->context)) cookie = log.edit->cookie;
  // ResolvePrivacy's decision without changing learning, UI or IPC state.
  const auto decision = EvaluatePrivacy(context, false, cookie, nullptr);
  constexpr auto level = logging::RuntimeLogLevel::Info;
  if (decision.secure) {
    if (log.secure) return;
    log.secure = true;
    log.previous.clear();
    RuntimeLog(level, "tip_state", {{"secure", true}, {"seq", ++log.seq}}, {true, false});
    return;
  }
  // Only automatic secure detection needs a successful probe to rule out IS_PASSWORD.
  if (decision.auto_secure_input &&
      (decision.scope_status == InputScopeProbeStatus::SessionFailed ||
       decision.scope_status == InputScopeProbeStatus::ReadFailed))
    return;
  // Never attribute an old document's pending text to a newly focused field.
  if (active_context_ && !SameComIdentity(active_context_, context) &&
      (composition_ || candidate_ui_.IsShowing() || candidate_ui_.IsShowingPredictions() ||
       !CurrentPreeditSurface().empty()))
    return;

  const core::PrivacyPolicy policy{false, decision.detailed_logging_allowed};
  const bool candidates = candidate_ui_.IsShowing();
  const bool predictions = candidate_ui_.IsShowingPredictions();
  const auto& window = candidate_ui_.window();
  const auto& items = candidate_ui_.items();
  const size_t count = candidates ? items.size() : 0;
  const auto selected = static_cast<size_t>(std::max(0, candidate_ui_.GetSelected()));
  const auto page = core::CandidatePageAt(selected, count, candidate_ui_.PageSplit());
  const auto preedit = CurrentDisplayedPreeditSurface();
  const auto reading = core_input_active_ && input_state_.kind() != core::InputStateKind::Idle
                           ? input_state_.Reading()
                           : CurrentPreeditSurface();
  const bool batch = ShowsBatchSegments();
  const size_t segments = batch                              ? shown_batch_segments_.size()
                          : ResizingSegment()                ? 2
                          : live_display_reading_ == reading ? live_display_segments_.size()
                                                             : 0;
  const auto length = [](const std::string& value) {
    return static_cast<uint64_t>(std::count_if(value.begin(), value.end(),
                                               [](unsigned char c) { return (c & 0xc0) != 0x80; }));
  };

  // RuntimeLogger omits empty keys. Pack the variable page into its fixed
  // initializer-list interface: at most 21 metadata/body fields plus two per row.
  using Field = logging::RuntimeLogField;
  std::array<Field, 21 + 2 * core::kCandidatePageSize> fields{};
  size_t n = 0;
  const auto mode = !keyboard_open_ ? "off" : alnum_mode_ ? "alnum" : "hiragana";
  fields[n++] = {"input_mode", SafeLogText(mode)};
  fields[n++] = {"composing", composition_ != nullptr};
  fields[n++] = {"preedit_code_points", length(preedit)};
  fields[n++] = {"reading_code_points", length(reading)};
  fields[n++] = {"preedit_text", SafeLogText(preedit)};
  fields[n++] = {"reading", SafeLogText(reading)};
  if (segments) {
    fields[n++] = {"segment_count", static_cast<uint64_t>(segments)};
    fields[n++] = {"focused_segment", static_cast<uint64_t>(batch ? batch_segment_cursor_ : 0)};
  }
  fields[n++] = {"ui", SafeLogText(candidates ? "candidate" : predictions ? "prediction" : "none")};
  fields[n++] = {"candidate_count", static_cast<uint64_t>(count)};
  fields[n++] = {"prediction_count",
                 static_cast<uint64_t>(predictions ? window.GetPredictionCount() : 0)};
  if (count) {
    fields[n++] = {"selected_index", static_cast<uint64_t>(selected)};
    fields[n++] = {"page_index", static_cast<uint64_t>(page.page)};
    fields[n++] = {"page_size", static_cast<uint64_t>(page.end - page.begin)};
    for (size_t i = page.begin; i < page.end && i - page.begin < core::kCandidatePageSize; ++i) {
      auto text = WideToUtf8(items[i].surface);
      const auto suffix = std::to_string(i - page.begin);
      fields[n++] = {"candidate_code_points_" + suffix, length(text)};
      fields[n++] = {"candidate_text_" + suffix, SafeLogText(std::move(text))};
    }
  }
  const bool draws = candidate_ui_.TipDraws();
  fields[n++] = {"ui_less", ui_less_mode_};
  fields[n++] = {"tip_draws", draws};
  RECT rect{};
  const auto read_rect = [&] {
    const ScopedPerMonitorDpiAwareness dpi_context;
    return GetWindowRect(window.handle(), &rect);
  };
  if (draws && window.IsVisible() && read_rect()) {
    fields[n++] = {"window_left", static_cast<int64_t>(rect.left)};
    fields[n++] = {"window_top", static_cast<int64_t>(rect.top)};
    fields[n++] = {"window_right", static_cast<int64_t>(rect.right)};
    fields[n++] = {"window_bottom", static_cast<int64_t>(rect.bottom)};
    fields[n++] = {"dpi", static_cast<uint64_t>(window.dpi())};
  }
  [&]<size_t... I>(std::index_sequence<I...>) {
    // Compare exactly what the logger discloses, excluding its leading ts
    // and the three per-write fields. Never cache disallowed body text.
    auto payload = TipRuntimeLogger().FormatRecord(level, "tip_state", {fields[I]...}, policy);
    const auto start = payload.find(',');
    if (start == std::string::npos) return;
    payload.erase(0, start);
    if (!log.Admit(std::move(payload), now.value_or(StateLog::Clock::now()))) return;
    Field trace{};
    const std::string_view id = active_key_trace_id_.empty() ? log.ui_trace : active_key_trace_id_;
    if (!id.empty()) trace = {"trace_id", SafeLogText(std::string(id))};
    RuntimeLog(level, "tip_state",
               {{"seq", log.seq}, {"dropped", log.dropped}, trace, fields[I]...}, policy);
    log.dropped = 0;
  }(std::make_index_sequence<std::tuple_size_v<decltype(fields)>>{});
} catch (...) {
  // Best-effort diagnostics must never change the result of a TSF call.
}

bool TextService::ShowsBatchSegments() const {
  if (core_input_active_ && (input_state_.kind() != core::InputStateKind::Idle || committing_ ||
                             !core_marked_surface_.empty() || core_action_in_progress_))
    return false;
  return emoji_mode_ == EmojiMode::Inactive &&
         (candidate_ui_.IsShowing() || ShowsClosedSelection()) && !shown_batch_segments_.empty();
}

const std::string& TextService::DisplayedBatchSegmentSurface(size_t index, bool* converted) const {
  const auto& segment = shown_batch_segments_[index];
  const size_t selection = index == batch_segment_cursor_
                               ? static_cast<size_t>(selected_candidate_idx_)
                               : batch_segment_selections_[index];
  const bool has_candidate = selection < segment.candidates.size();
  if (converted) *converted = has_candidate;
  return has_candidate ? segment.candidates[selection].surface : segment.reading;
}

HRESULT TextService::FocusBatchSegment(size_t index) {
  if (index >= shown_batch_segments_.size()) return E_INVALIDARG;
  batch_segment_selections_[batch_segment_cursor_] = static_cast<size_t>(selected_candidate_idx_);
  batch_segment_cursor_ = index;
  const auto& segment = shown_batch_segments_[batch_segment_cursor_];
  shown_candidates_ = BuildTipCandidates(segment.reading, segment.candidates, false, false);
  selected_candidate_idx_ = static_cast<int>(batch_segment_selections_[batch_segment_cursor_]);
  candidate_ui_.EndUI();
  return candidate_ui_.BeginUI(thread_mgr_, CompositionAnchorRect(),
                               BuildCandidateViews(shown_candidates_), selected_candidate_idx_,
                               shown_batch_notice_);
}

bool TextService::ShowsSelectedCoreCandidate() const {
  return core_input_active_ && !committing_ &&
         input_state_.kind() == core::InputStateKind::Selecting;
}

std::vector<DisplayedSegment> TextService::DisplayedBatchSegments() const {
  std::vector<DisplayedSegment> segments;
  if (!ShowsBatchSegments()) return segments;
  segments.reserve(shown_batch_segments_.size());
  for (size_t i = 0; i < shown_batch_segments_.size(); ++i) {
    bool converted = false;
    const std::string& surface = DisplayedBatchSegmentSurface(i, &converted);
    segments.push_back({static_cast<LONG>(Utf8ToWide(surface).size()), converted});
  }
  return segments;
}

std::string TextService::CurrentDisplayedPreeditSurface(bool* omit_reading) const {
  if (core_input_active_ && (input_state_.kind() != core::InputStateKind::Idle || committing_ ||
                             !core_marked_surface_.empty() || core_action_in_progress_)) {
    // DEV-1806: the marked text is still the reading, so the live answer for
    // it has not arrived. input_state_ is current here even when this runs
    // inside the key's own edit session, before preedit_kana_ follows it.
    if (!committing_ && !candidate_ui_.IsShowing() &&
        (input_state_.kind() == core::InputStateKind::Composing ||
         input_state_.kind() == core::InputStateKind::Previewing) &&
        core_marked_surface_ == input_state_.Reading()) {
      if (auto shown = LiveShownSurface(core_marked_surface_, true, omit_reading))
        return *std::move(shown);
    }
    return core_marked_surface_;
  }
  if (emoji_mode_ != EmojiMode::Inactive) return CurrentPreeditSurface();
  if (ShowsBatchSegments()) {
    std::string surface;
    for (size_t i = 0; i < shown_batch_segments_.size(); ++i)
      surface += DisplayedBatchSegmentSurface(i, nullptr);
    return surface;
  }
  if ((candidate_ui_.IsShowing() || ShowsClosedSelection()) && selected_candidate_idx_ >= 0 &&
      selected_candidate_idx_ < static_cast<int>(shown_candidates_.size())) {
    return shown_candidates_[static_cast<size_t>(selected_candidate_idx_)].field.surface;
  }
  if (local_settings_.LiveConversionSnapshot() &&
      live_display_reading_ == CurrentPreeditSurface() && !live_display_surface_.empty())
    return live_display_surface_;
  return CurrentPreeditSurface();
}

// DEV-1806 (docs/legacy-parity-spec.md section 2.3.1): the live conversion text
// a preedit showing `reading` displays, or nothing when it shows the reading.
// The answer for this very reading comes first, shown or carried. Otherwise
// the carried answer that keeps the longest converted start of `reading` (the
// latest on a tie) gives it, and the rest of the reading follows as typed, so
// the next answer only redraws the characters it changes.
std::optional<std::string> TextService::LiveShownSurface(const std::string& reading,
                                                         bool require_setting,
                                                         bool* omit_reading) const {
  if (reading.empty() || (require_setting && !local_settings_.LiveConversionSnapshot()) ||
      secure_input_.load(std::memory_order_relaxed))
    return std::nullopt;
  if (live_display_reading_ == reading && !live_display_surface_.empty())
    return live_display_surface_;
  CarriedLiveText best;
  bool best_exact = false;
  for (const auto& carry : live_carries_) {
    auto carried = CarryLiveText(carry.pieces, reading);
    const bool exact = carry.reading == reading;
    if (carried.reading_bytes == 0 || carried.reading_bytes < best.reading_bytes ||
        (carried.reading_bytes == best.reading_bytes && best_exact && !exact))
      continue;
    best = std::move(carried);
    best_exact = exact;
    if (omit_reading) *omit_reading = carry.omit_reading;
  }
  if (best.reading_bytes == 0) return std::nullopt;
  return best.surface + reading.substr(best.reading_bytes);
}

std::string TextService::DrawnReading() const {
  if (candidate_ui_.IsShowing() || ShowsClosedSelection()) return {};
  // Ahead of preedit_kana_ inside a key's own session, as in
  // CurrentDisplayedPreeditSurface.
  if (core_input_active_ && (input_state_.kind() == core::InputStateKind::Composing ||
                             input_state_.kind() == core::InputStateKind::Previewing))
    return input_state_.Reading();
  return CurrentPreeditSurface();
}

// `typed` is the reading as the preedit spells it, `reading` the one its flushed
// romaji gives. The text drawn for `typed` decides, not the live conversion
// setting: a setting switched since then has not redrawn the preedit. Before
// this reading is drawn, committing the text on screen would drop the keys typed
// since, so the text the next draw shows is committed.
std::optional<TextService::ShownCommitText> TextService::ShownTextToCommit(
    const std::string& typed, const std::string& reading, bool drawn_by_core) const {
  bool excluded = false;
  const auto live = LiveShownSurface(typed, /*require_setting=*/false, &excluded);
  const bool exact = live_display_reading_ == typed;
  ShownCommitText shown;
  if (composition_ && !typed.empty() && !composition_range_surface_.empty() &&
      composition_range_reading_ == typed) {
    shown.surface = composition_range_surface_;
  } else if (live && (exact || core_input_active_ || drawn_by_core) &&
             (local_settings_.LiveConversionSnapshot() || *live == composition_range_surface_)) {
    // Outside core the preedit shows no carried answer.
    shown.surface = *live;
  } else {
    return std::nullopt;
  }
  const bool is_live = live && *live == shown.surface;
  shown.answered = is_live && exact && typed == reading;
  // The flush of pending romaji replaces only the end the preedit showed as typed.
  size_t same = 0;
  while (same < typed.size() && same < reading.size() && typed[same] == reading[same]) ++same;
  while (same > 0 && (static_cast<unsigned char>(typed[same]) & 0xC0) == 0x80) --same;
  const std::string_view typed_end = std::string_view(typed).substr(same);
  if (!shown.surface.ends_with(typed_end)) return std::nullopt;
  if (is_live && exact && !typed_end.empty()) {
    // A letter before that end makes it the end of a word the answer converted.
    const std::string& tail =
        live_display_segments_.empty() ? shown.surface : live_display_segments_.back().surface;
    if (tail.size() > typed_end.size()) {
      const char before = tail[tail.size() - typed_end.size() - 1];
      if ((before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z')) return std::nullopt;
    }
    // Its segments no longer give the reading of a text with a mark or an English word.
    excluded = (live_display_segments_.empty() && live_display_auto_punctuation_) ||
               std::any_of(live_display_segments_.begin(), live_display_segments_.end(),
                           [](const auto& segment) {
                             return segment.auto_punctuation || segment.tag == kEnglishCandidateTag;
                           });
  }
  shown.surface.resize(shown.surface.size() - typed_end.size());
  shown.surface += reading.substr(same);
  shown.omit_reading = excluded && shown.surface != reading;
  return shown;
}

void TextService::OnCandidatesReady(void* context) {
  if (!context) return;
  auto* service = static_cast<TextService*>(context);
  StateAfter state_after{*service};
  std::optional<CandidateHealthState> health_state;
  std::string host_generation_id;
  {
    std::lock_guard<std::mutex> lock(service->health_state_mtx_);
    health_state = service->health_display_state_;
    host_generation_id = service->health_display_generation_id_;
  }
  if (health_state) service->candidate_ui_.SetHealthState(*health_state, host_generation_id);
  if (service->retry_finished_.exchange(false, std::memory_order_acq_rel)) {
    service->retry_in_flight_.store(false, std::memory_order_release);
    service->candidate_ui_.SetRetryInFlight(false);
    if (std::exchange(service->host_config_reload_pending_, false)) service->RetryModelFromUi();
  }
  service->RunPendingProofreadReconversion();
  service->ReadInputScopeFieldAfterActivation();
  service->PrefetchSelectedReconversion();
  service->ShowReconversionResult();
  // No answer comes to a lost Host's request: the mark does not wait for one.
  if (service->proofread_mark_ && !service->reconversion_list_ &&
      service->ReconversionHostUnavailable()) {
    LogReconversion("proofread", "host_unavailable");
    service->ClearReconversionState();
  }
  // M16: the prompt window opens here, after the key that asked for it has
  // returned, and takes the answer to its request.
  service->OpenPendingPromptDialog();
  service->ApplyTransformOutcome();
  service->ApplyLiveConversionResult();
  bool refreshing_settings = false;
  try {
    if (service->prediction_settings_changed_.load(std::memory_order_acquire)) {
      service->prediction_settings_refreshing_.store(true, std::memory_order_release);
      refreshing_settings = true;
      if (service->prediction_settings_changed_.exchange(false, std::memory_order_acq_rel)) {
        if (service->active_context_)
          (void)service->ResolvePrivacy(service->active_context_, false);
        service->prediction_settings_refreshing_.store(false, std::memory_order_release);
        refreshing_settings = false;
        // Changed settings re-evaluate the reading on screen as if nothing were shown.
        service->prediction_last_query_key_.clear();
        service->shown_prediction_key_.clear();
        service->RefreshPrediction(service->active_context_);
      }
      service->prediction_settings_refreshing_.store(false, std::memory_order_release);
      refreshing_settings = false;
    }
    service->ApplyPredictionResult();
    const uint64_t retry_generation =
        service->prediction_retry_generation_.exchange(0, std::memory_order_acq_rel);
    if (retry_generation != 0) {
      std::lock_guard lock(service->ipc_mtx_);
      if (retry_generation == service->prediction_generation_) {
        service->prediction_retry_scheduled_generation_ = retry_generation;
        service->prediction_retry_due_at_ =
            service->prediction_last_query_at_ + std::chrono::seconds(1);
      }
    }
    if (service->prediction_retry_scheduled_generation_ != 0) {
      const auto now = std::chrono::steady_clock::now();
      if (now < service->prediction_retry_due_at_) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   service->prediction_retry_due_at_ - now)
                                   .count() +
                               1;
        service->candidate_ui_.ScheduleCandidatesReady(static_cast<UINT>(remaining));
      } else {
        bool still_current = false;
        {
          std::lock_guard lock(service->ipc_mtx_);
          still_current =
              service->prediction_retry_scheduled_generation_ == service->prediction_generation_;
        }
        service->prediction_retry_scheduled_generation_ = 0;
        if (still_current) {
          // A retry re-evaluates the reading on screen as if nothing were shown.
          service->prediction_last_query_key_.clear();
          service->shown_prediction_key_.clear();
          service->RefreshPrediction(service->active_context_);
        }
      }
    }
  } catch (...) {
    if (refreshing_settings)
      service->prediction_settings_refreshing_.store(false, std::memory_order_release);
    service->ClearPrediction();
  }
  std::string trace_id;
  std::chrono::steady_clock::time_point trace_start;
  {
    std::lock_guard lock(service->candidates_mtx_);
    if (service->candidates_trace_pending_) {
      trace_id = service->candidates_trace_id_;
      trace_start = service->candidates_trace_start_;
      service->candidates_trace_pending_ = false;
    }
  }
  const auto ui_start = TipRuntimeLogger().enabled() && !trace_id.empty()
                            ? std::chrono::steady_clock::now()
                            : std::chrono::steady_clock::time_point{};
  // A held punctuation mark (spec §3.5.1) commits before the answer refreshes anything else.
  service->ResolvePunctuationConversionHoldIfReady();
  bool ui_applied;
  {
    struct RestoreTrace {
      StateLog* log;
      std::string_view previous;
      ~RestoreTrace() {
        if (log) log->ui_trace = previous;
      }
    } restore{service->state_log_.get(), {}};
    if (restore.log) restore.previous = std::exchange(restore.log->ui_trace, trace_id);
    ui_applied = service->ShowCandidateWindowFromCache();
  }
  // DEV-1813: the keys typed while the window waited run in it now.
  service->ReplayWindowWaitingKeysIfReady();
  if (ui_applied && ui_start != std::chrono::steady_clock::time_point{}) {
    const auto ui_end = std::chrono::steady_clock::now();
    TracePhase(trace_id, logging::Phase::UiApply,
               std::chrono::duration<double, std::milli>(ui_end - ui_start).count());
    if (trace_start != std::chrono::steady_clock::time_point{}) {
      TracePhase(trace_id, logging::Phase::Total,
                 std::chrono::duration<double, std::milli>(ui_end - trace_start).count());
    }
  }
}

RECT TextService::CompositionAnchorRect() {
  if (caret_rect_valid_) return caret_rect_;
  return CaretRectFromAnchor(CurrentCaretWin32Api(), CandidateAnchorPoint());
}

void TextService::LogPredictionOnce(PredictionLogReason reason) noexcept {
  const uint32_t bit = 1U << static_cast<unsigned>(reason);
  if (prediction_logged_reasons_.fetch_or(bit, std::memory_order_relaxed) & bit) return;
  try {
    const auto name = SafeLogText(PredictionLogReasonName(reason));
    if (reason == PredictionLogReason::WindowCreateFailed ||
        reason == PredictionLogReason::WindowShowFailed) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "prediction_state",
                 {{"reason", name},
                  {"stage", SafeLogText(candidate_ui_.window_failure_stage())},
                  {"hresult", static_cast<int64_t>(candidate_ui_.window_failure_hr())}});
    } else {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "prediction_state", {{"reason", name}});
    }
  } catch (...) {
  }
}

void TextService::ShowPredictionWindow() {
  StateAfter state_after{*this};
  std::vector<std::wstring> labels;
  for (const auto& candidate : shown_predictions_) labels.push_back(Utf8ToWide(candidate.surface));
  if (labels.empty()) {
    LogPredictionOnce(PredictionLogReason::NoAcceptablePrediction);
    candidate_ui_.HidePredictions();
    return;
  }
  // DEV-1938: a result that lands while the candidate window is awaited stays hidden.
  if (CandidateWindowDecided()) {
    LogPredictionOnce(PredictionLogReason::CandidateWindow);
    candidate_ui_.HidePredictions();
    return;
  }
  // Predictions are drawn by the TIP alone and never reach the candidate list
  // UI element (native-ui-spec §5.2). CandidateWindowDecided() above includes
  // candidate_ui_.IsShowing(), so ShowPredictions never declines for the list
  // here, and WindowShowFailed below means the prediction frame failed to draw.
  if (!candidate_ui_.ShowPredictions(CompositionAnchorRect(), labels)) {
    LogPredictionOnce(PredictionLogReason::WindowCreateFailed);
    return;
  }
  LogPredictionOnce(candidate_ui_.IsShowingPredictions() ? PredictionLogReason::Shown
                                                         : PredictionLogReason::WindowShowFailed);
}

void TextService::ClearPrediction() {
  AZOOKEY_ASSERT_UI_THREAD();
  candidate_ui_.CancelScheduledCandidatesReady();
  prediction_retry_scheduled_generation_ = 0;
  prediction_retry_generation_.store(0, std::memory_order_release);
  candidate_ui_.HidePredictions();
  shown_predictions_.clear();
  shown_prediction_key_.clear();
  // The duplicate-query hold in RefreshPrediction waits on the outstanding
  // query or its retry; both are dropped here, so the same reading must ask
  // again (DEV-1712).
  prediction_last_query_key_.clear();
  {
    std::lock_guard lock(ipc_mtx_);
    ++prediction_generation_;
    ipc_prediction_request_.reset();
  }
  {
    std::lock_guard lock(candidates_mtx_);
    prediction_result_.reset();
  }
}

void TextService::RefreshPrediction(ITfContext* context) {
  AZOOKEY_ASSERT_UI_THREAD();
  // A settings reload or a retry while the thread is without the focus asks
  // nothing (tsf-deep-integration-spec section 4.5, DEV-2094).
  if (thread_focus_lost_) {
    LogPredictionOnce(PredictionLogReason::ThreadFocusLost);
    ClearPrediction();
    return;
  }
  // Nor while the first key waits in the old document for the next one
  // (section 4.3, DEV-2733); the next key asks.
  if (HoldsShownFirstKey()) {
    ClearPrediction();
    return;
  }
  // The focused app's profile decides over the global switch (DEV-1985); the
  // menu still shows the global one (tsf-deep-integration-spec §4.5).
  const auto prediction =
      local_settings_.PredictionSettingFor(foreground_app_.Get(), WindowsAppNameEqual);
  if (!prediction.enabled) {
    LogPredictionOnce(prediction.by_app_profile ? PredictionLogReason::AppProfileDisabled
                                                : PredictionLogReason::Disabled);
    // Only the prediction mode goes; the candidate window stays for conversion.
    ClearPrediction();
    prediction_cache_.clear();
    prediction_last_query_key_.clear();
    return;
  }
  if (!prediction_allowed_.load(std::memory_order_relaxed)) {
    LogPredictionOnce(PredictionLogReason::NotAllowed);
    ClearPrediction();
    prediction_cache_.clear();
    prediction_last_query_key_.clear();
    return;
  }
  std::optional<PredictionLogReason> inactive;
  if (!context || !core_input_active_)
    inactive = PredictionLogReason::NoContext;
  else if (!keyboard_open_)
    inactive = PredictionLogReason::KeyboardClosed;
  else if (alnum_mode_)
    inactive = PredictionLogReason::AlphanumericMode;
  else if (CandidateWindowDecided())
    inactive = PredictionLogReason::CandidateWindow;
  else if (input_state_.kind() != core::InputStateKind::Composing &&
           input_state_.kind() != core::InputStateKind::Previewing)
    inactive = PredictionLogReason::NotComposing;
  else if (secure_input_.load(std::memory_order_relaxed))
    inactive = PredictionLogReason::SecureInput;
  if (inactive) {
    LogPredictionOnce(*inactive);
    ClearPrediction();
    return;
  }
  const std::string kana = input_state_.confirmed_kana();
  if (kana.empty()) {
    ClearPrediction();
    return;
  }
  const std::string cache_key =
      kana + '\0' + std::to_string(std::hash<std::string>{}(prediction_left_context_));
  const auto now = std::chrono::steady_clock::now();
  for (auto it = prediction_cache_.begin(); it != prediction_cache_.end();) {
    if (now - it->second.stored_at >= std::chrono::seconds(1))
      it = prediction_cache_.erase(it);
    else
      ++it;
  }
  // The window already answers this reading: the cache entry it came from may
  // have aged out since (a stalled UI thread, a later notification), but the
  // result is still current, so the window stays and nothing is asked again
  // (DEV-1754).
  if (!shown_predictions_.empty() && shown_prediction_key_ == cache_key) {
    candidate_ui_.CancelScheduledCandidatesReady();
    prediction_retry_scheduled_generation_ = 0;
    ShowPredictionWindow();
    return;
  }
  if (const auto cached = prediction_cache_.find(cache_key); cached != prediction_cache_.end()) {
    candidate_ui_.CancelScheduledCandidatesReady();
    prediction_retry_scheduled_generation_ = 0;
    shown_predictions_ = cached->second.predictions;
    if (shown_predictions_.empty())
      shown_prediction_key_.clear();
    else
      shown_prediction_key_ = cache_key;
    ShowPredictionWindow();
    return;
  }
  candidate_ui_.HidePredictions();
  shown_predictions_.clear();
  shown_prediction_key_.clear();
  if (prediction_last_query_key_ == cache_key &&
      now - prediction_last_query_at_ < std::chrono::seconds(1))
    return;
  prediction_last_query_key_ = cache_key;
  prediction_last_query_at_ = now;
  candidate_ui_.CancelScheduledCandidatesReady();
  prediction_retry_scheduled_generation_ = 0;
  {
    // A result for an earlier generation can no longer be shown; dropping it
    // with the generation bump keeps the slot to the queued reading only.
    std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
    prediction_result_.reset();
    ipc_prediction_request_ =
        PredictionRequest{++prediction_generation_,
                          kana,
                          prediction_left_context_,
                          CurrentActionTraceId(),
                          detailed_logging_allowed_.load(std::memory_order_relaxed),
                          secure_input_.load(std::memory_order_relaxed)};
  }
  LogPredictionOnce(PredictionLogReason::Queued);
  ipc_cv_.notify_one();
}

void TextService::ApplyPredictionResult() {
  AZOOKEY_ASSERT_UI_THREAD();
  std::optional<PredictionResult> result;
  {
    std::lock_guard lock(candidates_mtx_);
    result = std::move(prediction_result_);
    prediction_result_.reset();
  }
  const auto prediction =
      local_settings_.PredictionSettingFor(foreground_app_.Get(), WindowsAppNameEqual);
  if (!prediction.enabled) {
    if (result)
      LogPredictionOnce(prediction.by_app_profile ? PredictionLogReason::AppProfileDisabled
                                                  : PredictionLogReason::Disabled);
    // Only the prediction mode goes; the candidate window stays for conversion.
    ClearPrediction();
    prediction_cache_.clear();
    prediction_last_query_key_.clear();
    return;
  }
  // Called on every candidates-ready notification; only a delivered result is
  // worth a log record.
  if (!result) return;
  std::optional<PredictionLogReason> dropped;
  if (!active_context_)
    dropped = PredictionLogReason::NoContext;
  else if (secure_input_.load(std::memory_order_relaxed))
    dropped = PredictionLogReason::SecureInput;
  else if (!prediction_allowed_.load(std::memory_order_relaxed))
    dropped = PredictionLogReason::NotAllowed;
  else if (candidate_ui_.IsShowing())
    dropped = PredictionLogReason::CandidateWindow;
  else if (input_state_.confirmed_kana() != result->kana)
    dropped = PredictionLogReason::StaleReading;
  else if (prediction_left_context_ != result->left_side_context)
    dropped = PredictionLogReason::StaleContext;
  if (dropped) {
    LogPredictionOnce(*dropped);
    return;
  }
  bool stale_generation = false;
  {
    std::lock_guard lock(ipc_mtx_);
    stale_generation = prediction_generation_ != result->generation;
  }
  if (stale_generation) {
    LogPredictionOnce(PredictionLogReason::StaleGeneration);
    return;
  }
  result->predictions = FilterAcceptablePredictions(result->kana, std::move(result->predictions));
  const std::string cache_key =
      result->kana + '\0' + std::to_string(std::hash<std::string>{}(result->left_side_context));
  prediction_cache_[cache_key] =
      PredictionCacheEntry{result->predictions, std::chrono::steady_clock::now()};
  shown_predictions_ = std::move(result->predictions);
  if (shown_predictions_.empty())
    shown_prediction_key_.clear();
  else
    shown_prediction_key_ = cache_key;
  ShowPredictionWindow();
}

HRESULT TextService::AcceptPrediction(ITfContext* context, size_t index) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!context || index >= shown_predictions_.size() || !candidate_ui_.IsShowingPredictions())
    return S_FALSE;
  const std::string current = input_state_.confirmed_kana();
  const auto suffix = PredictionReadingSuffix(current, shown_predictions_[index]);
  if (!suffix) {
    ClearPrediction();
    return S_FALSE;
  }
  return ApplyPredictionReading(context, current + *suffix);
}

HRESULT TextService::ApplyPredictionReading(ITfContext* context, const std::string& reading) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!context || reading.empty()) return E_INVALIDARG;
  ClearPrediction();
  CancelPendingQueriesForLifecycle();
  core::HandleResult result;
  result.next = input_state_.WithComposition(reading, core::RomajiKanaConverter{});
  result.actions.push_back(core::ReplaceMarkedText{reading});
  result.actions.push_back(core::QueryCandidates{reading});
  return ApplyInputStateResult(context, std::move(result));
}

void TextService::PunctuationTimerTrampoline(void* context,
                                             DelayedActionTimer::Slot slot) noexcept {
  try {
    if (context) static_cast<TextService*>(context)->OnPunctuationTimer(slot);
  } catch (...) {
    LogComBoundaryException("TextService::OnPunctuationTimer", E_FAIL);
  }
}

void TextService::ArmIdlePunctuationTimer() {
  if (!punctuation_timer_.Create(&TextService::PunctuationTimerTrampoline, this)) return;
  const auto settings = local_settings_.DynamicPunctuationSnapshot();
  punctuation_timer_.Arm(DelayedActionTimer::kIdle, settings.idle_ms);
}

// Section 4.3.1: the idle timer expired, or section 7.3: the final request ran
// out of time.
void TextService::OnPunctuationTimer(DelayedActionTimer::Slot slot) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (slot == DelayedActionTimer::kFinal) {
    ResolveFinalPunctuationHold("timer");
    return;
  }
  const bool live_conversion = local_settings_.LiveConversionSnapshot();
  if (final_punctuation_hold_ || !active_context_ || committing_ ||
      !UsesIdleTimer(EffectiveDynamicPunctuation(), live_conversion) || !core_input_active_ ||
      (input_state_.kind() != core::InputStateKind::Composing &&
       input_state_.kind() != core::InputStateKind::Previewing) ||
      input_state_.awaiting_candidates() || candidate_ui_.IsShowing() ||
      live_query_reading_.empty() || live_query_reading_ != CurrentPreeditSurface())
    return;
  PostQueryLiveConversion(active_context_, live_query_reading_, LiveRequestTiming::Idle);
}

// Section 7.3: Enter with no punctuation applied yet waits for an
// auto_punctuation=true request instead of committing the displayed surface.
// The wait is asynchronous: the key is consumed, input_state_ stays as it was,
// and the commit runs when the response arrives, the timer expires or another
// key comes. Returns false when the commit should proceed at once.
bool TextService::BeginFinalPunctuationHold(ITfContext* context, const core::InputState& previous,
                                            core::HandleResult& result) {
  // An off key commits the surface shown now instead of waiting (spec §4.2).
  if (final_punctuation_hold_ || commit_before_close_ || !context || !core_input_active_ ||
      !input_state_.live_conversion())
    return false;
  if (previous.kind() != core::InputStateKind::Composing &&
      previous.kind() != core::InputStateKind::Previewing)
    return false;
  const bool commits = std::any_of(result.actions.begin(), result.actions.end(), [](const auto& a) {
    return std::holds_alternative<core::CommitMarkedText>(a);
  });
  if (!commits || candidate_ui_.IsShowing() || committing_ || IpcHostUnavailable()) return false;
  const std::string reading = CurrentPreeditSurface();
  if (reading.empty() || IsStandalonePunctuation(reading)) return false;
  const auto punctuation = EffectiveDynamicPunctuation();
  const bool live_conversion = local_settings_.LiveConversionSnapshot();
  // Eager results always carry the punctuation, and an onPause result that came
  // from an idle or final request and has not changed already does.
  const bool displayed_punctuated = live_display_auto_punctuation_ &&
                                    live_display_reading_ == reading &&
                                    !live_display_surface_.empty();
  if (!NeedsFinalPunctuationRequest(punctuation, live_conversion, displayed_punctuated))
    return false;
  if (ResolvePrivacy(context, false).secure) return false;
  // Without a timer the wait could never end; commit as before instead.
  if (!punctuation_timer_.Create(&TextService::PunctuationTimerTrampoline, this) ||
      !punctuation_timer_.Arm(DelayedActionTimer::kFinal, final_request_timeout_ms_))
    return false;
  punctuation_timer_.Cancel(DelayedActionTimer::kIdle);
  {
    // The typed request that is still in flight is no longer wanted.
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    if (ipc_inflight_id_ != 0 && ipc_thread_.joinable() && !ipc_stop_.load()) {
      ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({ipc_inflight_id_}),
                                 false, ipc_inflight_id_, 0, ipc_inflight_trace_id_});
      ipc_inflight_window_query_id_ = 0;
      TrimIpcSendQueueLocked();
      ipc_cv_.notify_one();
    }
  }
  PostQueryLiveConversion(context, reading, LiveRequestTiming::Final);
  FinalPunctuationHold hold;
  hold.context = context;
  hold.result = std::move(result);
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    hold.request_id = ipc_pending_id_;
  }
  final_punctuation_hold_ = std::move(hold);
  LogKeyPathHold("begin", "enter");
  return true;
}

void TextService::ResolveFinalPunctuationHold(std::string_view route) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!final_punctuation_hold_) return;
  auto hold = std::move(*final_punctuation_hold_);
  StateAfter state_after{*this, hold.context.get()};
  final_punctuation_hold_.reset();
  punctuation_timer_.Cancel(DelayedActionTimer::kFinal);
  if (hold.replay) {
    // Spec §3.5.1: the held punctuation mark runs now, with whatever candidate arrived.
    // Without one it only joins the reading.
    if (!PreparePunctuationConversion(hold.reading)) {
      auto cached = CoreCandidatesFromCache();
      if (!cached.empty() && cached.front().reading == hold.reading &&
          (input_state_.kind() == core::InputStateKind::Composing ||
           input_state_.kind() == core::InputStateKind::Previewing) &&
          !input_state_.awaiting_candidates())
        input_state_ = input_state_.HandleCandidatesArrived(std::move(cached)).next;
    }
    hold.result = input_state_.HandleEvent(*hold.replay);
  }
  // The commit runs outside the key handler, so its edit session can be refused.
  // The composition then stays (rolled back) and the next Enter commits it.
  const HRESULT hr = ApplyInputStateResult(hold.context.get(), std::move(hold.result));
  if (FAILED(hr)) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "final_punctuation_commit_failed",
               {{"hresult", static_cast<uint64_t>(static_cast<uint32_t>(hr))}});
  }
  // A commit the document did not run now stays pending for a later session.
  LogKeyPathHold("resolve", route, FAILED(hr) ? "failed" : (committing_ ? "pending" : "completed"));
  // DEV-1794: the keys typed during the wait run now, in order, after the commit.
  if (!window_waiting_keys_.empty()) (void)ReplayWindowWaitingKeys(hold.context.get());
}

void TextService::AbortFinalPunctuationHold() {
  if (final_punctuation_hold_) LogKeyPathHold("abort", "lifecycle");
  // The keys that waited for the dropped commit go with it (DEV-1794).
  if (final_punctuation_hold_ && !final_punctuation_hold_->replay) window_waiting_keys_.clear();
  final_punctuation_hold_.reset();
  punctuation_timer_.Cancel(DelayedActionTimer::kFinal);
}

// Section 7.4: the commit of a live surface that has segments is observed per
// segment, with each automatic mark flagged and without a reading, so a mark
// never reaches learning. The surface of every segment comes from the Host's
// own strings, never from slicing the UTF-16 offsets (section 5.1). One without
// segments is a single pair with the whole reading (legacy-parity-spec 2.3.1).
void TextService::AdoptLiveCommitObservation(ITfContext* context) {
  AdoptLiveSegmentsObservation(context, live_display_segments_, live_display_surface_,
                               live_display_reading_);
}

void TextService::AdoptLiveSegmentsObservation(ITfContext* context,
                                               const std::vector<ipc::LiveSegment>& segments,
                                               const std::string& surface,
                                               const std::string& reading) {
  if (segments.empty()) {
    if (!live_display_whole_observable_ || surface.empty() || reading.empty()) return;
    ipc::LiveSegment whole;
    whole.score = 1.0;
    whole.surface = surface;
    whole.reading = reading;
    AdoptLiveSegmentsObservation(context, {std::move(whole)}, surface, reading);
    return;
  }
  std::string joined;
  for (const auto& segment : segments) {
    if (segment.surface.empty() || (!segment.auto_punctuation && segment.reading.empty())) return;
    joined += segment.surface;
  }
  if (joined != surface) return;
  const auto privacy = ResolvePrivacy(context, false);
  const bool learning = privacy.learning_allowed && batch_learning_allowed_;
  const auto make = [&](const ipc::LiveSegment& segment) {
    PendingCommitObservation observed;
    observed.reading = segment.auto_punctuation ? std::string{} : segment.reading;
    observed.chosen.surface = segment.surface;
    observed.chosen.reading = observed.reading;
    observed.chosen.score = segment.score;
    observed.chosen.source = "live";
    // M63 section 11: an English segment's reading is its raw romaji, and the
    // tag routes it to the English channel instead of kana learning.
    observed.chosen.tag = segment.tag;
    observed.secure = privacy.secure;
    observed.learning_allowed = learning;
    observed.is_auto_punctuation = segment.auto_punctuation;
    return observed;
  };
  if (segments.size() == 1 && !segments.front().auto_punctuation) {
    pending_commit_observation_ = make(segments.front());
    return;
  }
  PendingCommitObservation batch;
  batch.reading = live_display_reading_;
  batch.chosen.surface = surface;
  batch.chosen.reading = live_display_reading_;
  batch.chosen.source = "live";
  batch.secure = privacy.secure;
  batch.learning_allowed = learning;
  for (const auto& segment : segments) batch.segments.push_back(make(segment));
  pending_commit_observation_ = std::move(batch);
}

// Spec §3.5.1: the candidate a punctuation mark commits. With live conversion it is the
// displayed surface without a trailing automatic mark, which the typed one
// replaces; otherwise the cached first candidate of the reading. Returns false
// when neither is there yet.
bool TextService::PreparePunctuationConversion(const std::string& reading) {
  punctuation_live_segments_.reset();
  // Waiting for the Space answer: the mark joins the reading as with off.
  if (input_state_.awaiting_candidates()) return false;
  // A punctuated surface without segments cannot drop its automatic mark, so
  // it is not used; the first candidate is asked for instead.
  if (input_state_.live_conversion() && live_display_reading_ == reading &&
      !live_display_surface_.empty() &&
      !(live_display_auto_punctuation_ && live_display_segments_.empty())) {
    auto segments = live_display_segments_;
    std::string surface = live_display_surface_;
    if (!segments.empty() && segments.back().auto_punctuation) {
      surface.clear();
      segments.pop_back();
      for (const auto& segment : segments) surface += segment.surface;
    }
    if (!surface.empty()) {
      core::Candidate candidate;
      candidate.surface = surface;
      candidate.reading = reading;
      input_state_ = input_state_.HandleCandidatesArrived({std::move(candidate)}).next;
      punctuation_live_segments_ = std::move(segments);
      return true;
    }
  }
  const auto& cached = input_state_.candidates();
  return !cached.empty() && cached.front().reading == reading;
}

// Spec §3.5.1: waits up to the final request timeout for the first candidate
// of the reading. The key is consumed and replayed when the candidate arrives,
// the timer expires or another key comes. Returns false when the key should
// run at once (it then joins the reading).
bool TextService::BeginPunctuationConversionHold(ITfContext* context,
                                                 const core::UserActionEvent& event,
                                                 const std::string& reading) {
  if (final_punctuation_hold_ || !context || committing_ || input_state_.awaiting_candidates() ||
      IpcHostUnavailable())
    return false;
  if (!punctuation_timer_.Create(&TextService::PunctuationTimerTrampoline, this) ||
      !punctuation_timer_.Arm(DelayedActionTimer::kFinal, final_request_timeout_ms_))
    return false;
  punctuation_timer_.Cancel(DelayedActionTimer::kIdle);
  core_cached_metadata_.clear();
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    candidates_.clear();
    candidate_window_show_pending_ = false;
  }
  PostQueryCandidates(context, reading, true);
  FinalPunctuationHold hold;
  hold.context = context;
  hold.replay = event;
  hold.reading = reading;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    hold.request_id = ipc_pending_id_;
  }
  final_punctuation_hold_ = std::move(hold);
  return true;
}

void TextService::ResolvePunctuationConversionHoldIfReady() {
  if (!final_punctuation_hold_ || !final_punctuation_hold_->replay) return;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    if (candidates_.empty() ||
        candidates_.front().field.reading != final_punctuation_hold_->reading)
      return;
  }
  ResolveFinalPunctuationHold("response");
}

void TextService::ObservePunctuationConversion(ITfContext* context,
                                               const core::ObserveCommit& observe) {
  if (punctuation_live_segments_) {
    const auto segments = std::move(*punctuation_live_segments_);
    punctuation_live_segments_.reset();
    commit_readings_ = LiveReadings(segments, observe.surface, observe.reading);
    AdoptLiveSegmentsObservation(context, segments, observe.surface, observe.reading);
    return;
  }
  if (core_cached_metadata_.empty()) return;
  const auto& chosen = core_cached_metadata_.front();
  if (chosen.field.surface == observe.surface) commit_readings_ = {{chosen.field, {}}};
  if (chosen.field.surface != observe.surface || !IsHostConversionOf(chosen, observe.reading))
    return;
  const auto privacy = ResolvePrivacy(context, false);
  pending_commit_observation_ =
      PendingCommitObservation{observe.reading,
                               chosen.field,
                               HostCandidateFields(core_cached_metadata_),
                               {},
                               privacy.secure,
                               privacy.learning_allowed && batch_learning_allowed_};
}

// A held commit (section 7.3) resolves on the response to its final request,
// whether or not that response could be displayed.
void TextService::ApplyLiveConversionResult() {
  const auto consumed = ApplyLiveConversionResultImpl();
  if (consumed && final_punctuation_hold_ && *consumed == final_punctuation_hold_->request_id)
    ResolveFinalPunctuationHold("response");
}

std::optional<uint64_t> TextService::ApplyLiveConversionResultImpl() {
  std::optional<LiveConversionResult> result;
  std::optional<uint64_t> consumed;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    result = std::move(live_conversion_result_);
    live_conversion_result_.reset();
    if (result) consumed = result->request_id;
    if (candidate_window_show_pending_) result.reset();
  }
  if (!result || result->surface.empty() || !active_context_ ||
      !local_settings_.LiveConversionSnapshot() || candidate_ui_.IsShowing() ||
      result->reading != CurrentPreeditSurface() ||
      (core_input_active_ && input_state_.kind() != core::InputStateKind::Composing &&
       input_state_.kind() != core::InputStateKind::Previewing))
    return consumed;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    if (!IsFreshQueryResult(ipc_has_request_, ipc_pending_id_, result->request_id)) return consumed;
  }
  const auto ui_start = TipRuntimeLogger().enabled() && !result->trace_id.empty()
                            ? std::chrono::steady_clock::now()
                            : std::chrono::steady_clock::time_point{};
  // DEV-1806: a reading that ends in pending romaji is no start of the next
  // one ("かk" before "かき"), so only a reading without it is carried. The
  // new list is built before any state changes, so a failed allocation leaves
  // everything as it was.
  auto carries = live_carries_;
  if (!romaji_.HasPending()) {
    auto pieces = BuildLivePieces(result->reading, result->surface, result->segments,
                                  result->auto_punctuation);
    std::erase_if(carries,
                  [&](const LiveCarry& carry) { return carry.reading == result->reading; });
    if (!pieces.empty()) {
      // English segments can have raw readings that do not align to the
      // typed kana. Keep the exclusion even when BuildLivePieces falls back
      // to a single unsegmented piece.
      const bool omit_reading =
          std::any_of(result->segments.begin(), result->segments.end(), [](const auto& segment) {
            return segment.tag == kEnglishCandidateTag || segment.auto_punctuation;
          });
      carries.push_back({result->reading, std::move(pieces), omit_reading});
      if (carries.size() > kMaxLiveCarries) carries.erase(carries.begin());
    }
  }
  const std::string previous_marked = core_marked_surface_;
  const std::string previous_reading = live_display_reading_;
  const std::string previous_surface = live_display_surface_;
  auto previous_segments = std::move(live_display_segments_);
  const bool previous_auto_punctuation = live_display_auto_punctuation_;
  const bool previous_whole_observable = live_display_whole_observable_;
  auto previous_carries = std::exchange(live_carries_, std::move(carries));
  live_display_reading_ = result->reading;
  live_display_surface_ = result->surface;
  live_display_segments_ = std::move(result->segments);
  live_display_auto_punctuation_ = result->auto_punctuation;
  // Without segments nothing tells an automatic mark or an English word from the
  // conversion, so a request for marks and a reading with letters are left out.
  // An answer equal to the reading is a commit of the reading, not of a conversion.
  live_display_whole_observable_ =
      result->observable && live_display_segments_.empty() && !result->auto_punctuation &&
      result->surface != result->reading &&
      std::none_of(result->reading.begin(), result->reading.end(),
                   [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
  if (core_input_active_) core_marked_surface_ = result->surface;
  // An app that queues the write below shows the text before this answer until then.
  std::string previous_drawn_reading = std::exchange(composition_range_reading_, {});
  const HRESULT update_hr = RequestPreeditUpdate(active_context_);
  if (update_hr == E_OUTOFMEMORY) {
    composition_range_reading_ = std::move(previous_drawn_reading);
    core_marked_surface_ = previous_marked;
    live_display_reading_ = previous_reading;
    live_display_surface_ = previous_surface;
    live_display_segments_ = std::move(previous_segments);
    live_display_auto_punctuation_ = previous_auto_punctuation;
    live_display_whole_observable_ = previous_whole_observable;
    live_carries_ = std::move(previous_carries);
    return consumed;
  }
  if (SUCCEEDED(update_hr) && ui_start != std::chrono::steady_clock::time_point{}) {
    const auto ui_end = std::chrono::steady_clock::now();
    TracePhase(result->trace_id, logging::Phase::UiApply,
               std::chrono::duration<double, std::milli>(ui_end - ui_start).count());
    if (result->trace_start != std::chrono::steady_clock::time_point{}) {
      TracePhase(result->trace_id, logging::Phase::Total,
                 std::chrono::duration<double, std::milli>(ui_end - result->trace_start).count());
    }
  }
  return consumed;
}

void TextService::ClearReconversionState(bool keep_mark) {
  const bool had_reconversion_ui = reconversion_list_ != nullptr;
  reconversion_select_pending_ = false;
  if (reconversion_list_) {
    reconversion_list_->Release();
    reconversion_list_ = nullptr;
  }
  if (reconversion_range_) {
    reconversion_range_->Release();
    reconversion_range_ = nullptr;
  }
  reconversion_surface_.clear();
  reconversion_shown_reading_.clear();
  reconversion_shown_candidates_.clear();
  reconversion_shown_origins_.clear();
  reconversion_suggestions_.clear();
  reconversion_prefetch_surface_.clear();
  if (had_reconversion_ui && candidate_ui_.IsShowing()) candidate_ui_.EndUI();
  ++reconversion_generation_;
  if (!keep_mark) EndProofreadMark();
}

void TextService::PrefetchSelectedReconversion() {
  if (!reconversion_prefetch_pending_) return;
  reconversion_prefetch_pending_ = false;
  if (reconversion_range_) return;
  ITfContext* context = text_edit_context_;
  if (!context || ResolvePrivacy(context, false).secure || !preedit_kana_.empty() || composition_)
    return;
  auto* function = new (std::nothrow) ReconversionFunction(client_id_, {});
  if (!function) return;
  ITfRange* selected = nullptr;
  std::wstring surface;
  const HRESULT hr = function->CaptureSelection(context, &selected, surface);
  function->Release();
  if (selected) selected->Release();
  if (FAILED(hr) || surface.empty()) return;
  const std::string utf8 = WideToUtf8(surface);
  if (utf8.empty()) return;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    if (surface == reconversion_cache_surface_ && !reconversion_cache_candidates_.empty() &&
        SameComIdentity(context, reconversion_cache_context_))
      return;
    reconversion_cache_surface_.clear();
    reconversion_cache_candidates_.clear();
    reconversion_cache_reading_.clear();
  }
  if (reconversion_cache_context_) reconversion_cache_context_->Release();
  reconversion_cache_context_ = context;
  reconversion_cache_context_->AddRef();
  const uint64_t generation = ++reconversion_generation_;
  reconversion_prefetch_surface_ = surface;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    ipc_reconversion_request_ = ReconversionRequest{generation, utf8, CurrentActionTraceId()};
  }
  ipc_cv_.notify_one();
  LogReconversion("prefetch", "requested");
}

namespace {

// The application's top-level window, which the prompt window is centered on
// (and owned by, when it is a window of this thread: PromptDialog::Create).
HWND PromptOwnerWindow(ITfContext* context) {
  HWND window = nullptr;
  Microsoft::WRL::ComPtr<ITfContextView> view;
  if (context && SUCCEEDED(context->GetActiveView(&view)) && view) (void)view->GetWnd(&window);
  if (!window) window = GetForegroundWindow();
  return window ? GetAncestor(window, GA_ROOT) : nullptr;
}

// The window looks at its request this long after the worker's deadline, for
// a request the worker never sent (it may be reconnecting to the Host).
constexpr int kTransformCheckGraceMs = 1000;

// M16 stages for the log: fixed names, never the selection, the prompt or the
// result (privacy-and-secure-input-spec section 8).
void LogMagicConversion(std::string_view stage, HRESULT hr = S_OK) noexcept {
  try {
    TipRuntimeLog(TipRuntimeLogger(), logging::RuntimeLogLevel::Info, "magic_conversion",
                  {{"stage", logging::RuntimeLogSafeText(std::string(stage))},
                   {"hr", static_cast<int64_t>(hr)}});
  } catch (...) {
  }
}

bool IsDoubleTapKey(WPARAM key) { return key == VK_OEM_ATTN || key == core::vk::kDbeHiragana; }

// legacy-parity-spec §4.1: the longest interval of a double tap.
constexpr uint64_t kDoubleTapMs = 500;
// SPI_GETKEYBOARDDELAY: 0 (about 250 ms) to 3 (about 1 second).
constexpr uint64_t kRepeatDelayStepMs = 250;
// The coarsest step of GetTickCount64 and of the message time.
constexpr uint32_t kClockTickMs = 16;

// A second press with bit 30 set must also come within this. The real delay
// varies with the hardware, so a margin keeps a held key's first repeat out.
constexpr uint64_t DoubleTapLimitWhileDownMs(uint64_t repeat_delay) {
  return repeat_delay * 8 / 10;
}

// A held key would have repeated within this time, so a press after it is new.
constexpr uint64_t QuietBeforeNewPressMs(uint64_t repeat_delay) { return repeat_delay + 250; }

// But the app may keep a held key's repeats to itself, as an open menu does, so
// two of them may follow such a time. A pair whose first press may be a repeat
// must be further apart than repeats are: their rate may be off by 20 %, and
// the clock by one tick.
constexpr uint64_t LongestRepeatIntervalMs(uint64_t repeat_interval) {
  return repeat_interval * 5 / 4 + kClockTickMs;
}

// The key itself, whatever virtual key the modifiers give it; 0 if not sent.
constexpr UINT KeyScanCode(LPARAM key_data) {
  return static_cast<UINT>(static_cast<ULONG_PTR>(key_data) >> 16) & 0x1ff;
}

TextService::KeyRepeatSettings ReadKeyRepeatSettings() noexcept {
  TextService::KeyRepeatSettings settings;
  FILTERKEYS filter_keys{};
  filter_keys.cbSize = sizeof(filter_keys);
  settings.read =
      SystemParametersInfoW(SPI_GETKEYBOARDDELAY, 0, &settings.delay, 0) != FALSE &&
      SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &settings.speed, 0) != FALSE &&
      SystemParametersInfoW(SPI_GETFILTERKEYS, sizeof(filter_keys), &filter_keys, 0) != FALSE;
  settings.filter_keys = (filter_keys.dwFlags & FKF_FILTERKEYSON) != 0;
  return settings;
}

}  // namespace

void TextService::ForgetDoubleTapUnless(WPARAM key) noexcept {
  if (!IsDoubleTapKey(key)) double_tap_key_ = 0;
}

void TextService::NoteDoubleTapKeySeen(WPARAM key, LPARAM key_data) noexcept {
  last_key_ = key;
  last_key_scan_ = KeyScanCode(key_data);
  last_key_ms_ = DoubleTapNowMs();
  if (IsDoubleTapKey(key)) double_tap_seen_ms_[key == VK_OEM_ATTN ? 0 : 1] = last_key_ms_;
}

void TextService::NoteDoubleTapKeysUnseen() noexcept {
  double_tap_focus_ms_ = DoubleTapNowMs();
  double_tap_seen_ms_.fill(*double_tap_focus_ms_);
}

std::optional<uint64_t> TextService::MayBeHeldSince(WPARAM key, LPARAM key_data) const noexcept {
  // Only the last key pressed repeats, so no key before the last one matters.
  const bool other_virtual_key =
      last_key_ != key && last_key_scan_ != 0 && last_key_scan_ == KeyScanCode(key_data);
  if (!other_virtual_key) return double_tap_focus_ms_;
  return (std::max)(last_key_ms_, double_tap_focus_ms_.value_or(0));
}

uint64_t TextService::DoubleTapNowMs() const noexcept {
#ifdef AZOOKEY_TSF_TESTING
  if (double_tap_now_for_test_) return *double_tap_now_for_test_;
#endif
  return GetTickCount64();
}

uint64_t TextService::KeyMessageMs(uint64_t now) const noexcept {
  uint32_t message_time = static_cast<uint32_t>(GetMessageTime());
#ifdef AZOOKEY_TSF_TESTING
  if (double_tap_now_for_test_)
    message_time = key_message_time_for_test_.value_or(static_cast<uint32_t>(now));
#endif
  // Both clocks count from the system start, the message's in 32 bits: the
  // difference in 32 bits is right across its wrap every 49.7 days.
  const uint32_t age = static_cast<uint32_t>(now) - message_time;
  // The message's clock may be a tick ahead of `now`.
  if (0 - age <= kClockTickMs) return now;
  return age < now ? now - age : 0;
}

std::optional<TextService::KeyRepeatTimes> TextService::ReadKeyRepeatTimes() const noexcept {
  KeyRepeatSettings settings;
#ifdef AZOOKEY_TSF_TESTING
  if (key_repeat_for_test_)
    settings = *key_repeat_for_test_;
  else
#endif
    settings = ReadKeyRepeatSettings();
  if (!settings.read || settings.delay < 0 || settings.delay > 3 || settings.speed > 31) {
    LogMagicConversion("repeat_delay_unavailable");
    return std::nullopt;
  }
  // FilterKeys repeats a held key after its own delay, which may be shorter.
  if (settings.filter_keys) {
    LogMagicConversion("filter_keys");
    return std::nullopt;
  }
  // The speed runs linearly from about 2.5 to about 30 repeats per second.
  return KeyRepeatTimes{(static_cast<uint64_t>(settings.delay) + 1) * kRepeatDelayStepMs,
                        62000 / (155 + 55 * static_cast<uint64_t>(settings.speed))};
}

std::optional<core::UserAction> TextService::TakeDoubleTap(WPARAM key, LPARAM key_data,
                                                           uint32_t modifiers) {
  // legacy-parity-spec §4.1: two presses of the same key within 500 ms, with
  // no modifier and no other key between. A held key repeats with bit 30 (the
  // previous key state) set, but the Japanese 106 driver sets it on a new press
  // too: it sends no key-up for these keys until the other one is pressed.
  if (!IsDoubleTapKey(key)) return std::nullopt;
  const bool was_down = (key_data & kKeyWasDown) != 0;
  // Repeats merged into one message, or a key handled long after its press,
  // say nothing about when the key was pressed.
  const bool untimed = LOWORD(key_data) > 1 || replaying_waiting_key_;
  const uint64_t now = DoubleTapNowMs();
  const uint64_t message_at = KeyMessageMs(now);
  const bool pending = double_tap_key_ == key;
  bool second = pending && now - double_tap_at_ms_ < kDoubleTapMs;
  bool counts = modifiers == 0;
  if (counts && was_down) {
    const uint64_t seen_at = double_tap_seen_ms_[key == VK_OEM_ATTN ? 0 : 1];
    // The OS settings are read only for a press that some setting would count,
    // so not for each repeat of a held key at the usual rates.
    std::optional<KeyRepeatTimes> times;
    if (!untimed && (second || message_at >= seen_at + QuietBeforeNewPressMs(kRepeatDelayStepMs)))
      times = ReadKeyRepeatTimes();
    // Timed from the first press's message to now: at least the real interval,
    // even when the app was busy or its message time is an older message's.
    second = second && times && !double_tap_untimed_ &&
             now - double_tap_message_ms_ < DoubleTapLimitWhileDownMs(times->delay_ms);
    // The other way round, at most the real interval.
    if (second &&
        (double_tap_was_down_ ||
         (double_tap_held_ms_ &&
          double_tap_message_ms_ < *double_tap_held_ms_ + QuietBeforeNewPressMs(times->delay_ms))))
      second = message_at >= double_tap_at_ms_ + LongestRepeatIntervalMs(times->interval_ms);
    counts = second || (times && message_at >= seen_at + QuietBeforeNewPressMs(times->delay_ms));
  }
  if (!counts) {
    // Logged only where it stops what would have been a double tap.
    if (was_down && pending) LogMagicConversion("key_repeat");
    double_tap_key_ = 0;
    return std::nullopt;
  }
  if (second) {
    double_tap_key_ = 0;
    return key == VK_OEM_ATTN ? core::UserAction::StartAlnumDouble
                              : core::UserAction::StartKanaDouble;
  }
  double_tap_key_ = key;
  double_tap_at_ms_ = now;
  double_tap_message_ms_ = message_at;
  double_tap_untimed_ = untimed;
  double_tap_was_down_ = was_down;
  double_tap_held_ms_ = MayBeHeldSince(key, key_data);
  return std::nullopt;
}

void TextService::BeginMagicConversion(ITfContext* context, core::UserAction double_tap) {
  const auto ai_settings = local_settings_.AiSnapshot();
  if (!ai_settings.magic_conversion) return LogMagicConversion("disabled");
  if (magic_session_) return LogMagicConversion("already_open");
  if (!context) return LogMagicConversion("no_context");
  // The TIP's own facts, not input_state_: the legacy key path leaves that
  // state behind the composition.
  if (composition_ || committing_ || !preedit_kana_.empty() || romaji_.HasPending())
    return LogMagicConversion("composing");
  if (!ipc_host_transform_selected_text_.load(std::memory_order_relaxed))
    return LogMagicConversion("host_unsupported");
  // core maps the double tap to the window's initial prompt.
  std::optional<core::PromptPreset> preset;
  core::UserActionEvent event;
  event.action = double_tap;
  for (const auto& action : core::InputState{}.HandleEvent(event).actions) {
    if (const auto* show = std::get_if<core::ShowReplaceSuggestionPrompt>(&action))
      preset = show->preset;
  }
  if (!preset) return LogMagicConversion("no_prompt");

  // The window opens from the candidate window's message, after this key
  // returns; a session whose message cannot be posted would never open.
  const auto open = [this](MagicConversionSession&& opened, std::string_view stage) {
    magic_session_ = std::move(opened);
    LogMagicConversion(stage);
    if (candidate_ui_.PostCandidatesReady()) return;
    magic_session_.reset();
    LogMagicConversion("post_failed");
  };
  const auto privacy = ResolvePrivacy(context, /*evaluate_ai=*/true);
  MagicConversionSession session;
  session.context = context;
  session.owner = PromptOwnerWindow(context);
  if (privacy.secure) {
    // Nothing is read from a secure field; the window only says why
    // (ai-backend-spec section 7.5).
    session.model = PromptDialogModel::ForNotice(PromptNotice::Secure);
    return open(std::move(session), "secure_notice");
  }
  // The selection goes to an external AI only (ai-backend-spec section 4.1).
  if (!privacy.ai.ai || !privacy.ai.external || privacy.backend != "openai") {
    // Without the consent alone nothing is read either; the window says where
    // to turn it on (ai-backend-spec section 7.5).
    if (privacy.external_ai_needs_consent && privacy.backend == "openai") {
      session.model = PromptDialogModel::ForNotice(PromptNotice::ConsentRequired);
      return open(std::move(session), "consent_notice");
    }
    return LogMagicConversion("ai_not_allowed");
  }
  SelectedTextCapture capture;
  switch (ReadSelectedText(context, client_id_, kMaxTransformSelectionUnits, capture,
                           proofread_selection_.Get(), proofread_left_range_.Get())) {
    case SelectedTextRead::Ok:
      break;
    case SelectedTextRead::TooLong:
      session.model = PromptDialogModel::ForNotice(PromptNotice::SelectionTooLong);
      return open(std::move(session), "too_long_notice");
    case SelectedTextRead::Empty:
      return LogMagicConversion("no_selection");
    case SelectedTextRead::Failed:
      return LogMagicConversion("read_failed");
  }
  session.request.selection = WideToUtf8(capture.text);
  if (session.request.selection.empty()) return LogMagicConversion("encode_failed");
  session.request.mode = "free";
  // The surrounding text is not sent until DEV-1965 decides on it.
  session.request.context.clear();
  session.request.secure = false;
  session.request.ai_allowed = true;
  session.request.external_ai_allowed = true;
  session.request.ai_backend = privacy.backend;
  session.wait_ms = ai_settings.timeout_ms + 5000;
#ifdef AZOOKEY_TSF_TESTING
  if (transform_wait_ms_for_test_) session.wait_ms = *transform_wait_ms_for_test_;
#endif
  session.range = std::move(capture.range);
  session.original = std::move(capture.text);
  session.tip_selected = capture.tip_selected;
  // The app's promptPrefix (app-profile-spec §4.1), resolved while the app's
  // field has the focus: the window's own focus would change the window class.
  std::string prompt_prefix;
  if (const auto settings = local_settings_.Snapshot(); settings.profiles) {
    if (const auto value = settings.profiles->ResolveField("promptPrefix", foreground_app_.Get(),
                                                           WindowsAppNameEqual);
        value && value->IsString())
      prompt_prefix = value->AsString();
  }
  session.model =
      PromptDialogModel::ForSelection(*preset, session.original, std::move(prompt_prefix));
  open(std::move(session), "opened");
}

void TextService::OpenPendingPromptDialog() {
  if (!magic_session_ || !magic_session_->open_pending) return;
  magic_session_->open_pending = false;
#ifdef AZOOKEY_TSF_TESTING
  if (prompt_dialog_headless_for_test_) return;
#endif
  PromptDialog::Callbacks callbacks;
  callbacks.submit = [this](std::wstring prompt) { SubmitMagicConversion(std::move(prompt)); };
  callbacks.apply = [this] { ApplyMagicConversion(); };
  callbacks.cancel = [this] { CancelMagicConversion(); };
  callbacks.check = [this] { ApplyTransformOutcome(); };
  if (!prompt_dialog_.Create(magic_session_->owner, std::move(callbacks))) {
    LogMagicConversion("window_failed");
    magic_session_.reset();
    return;
  }
  prompt_dialog_.Update(magic_session_->model.view());
#ifdef AZOOKEY_TSF_TESTING
  if (prompt_dialog_hidden_for_test_) return;
#endif
  prompt_dialog_.Show();
}

void TextService::UpdatePromptDialog() {
  if (magic_session_ && prompt_dialog_.IsOpen())
    prompt_dialog_.Update(magic_session_->model.view());
}

void TextService::SubmitMagicConversion(std::wstring prompt) {
  if (!magic_session_ || !magic_session_->range) return;
  auto& session = *magic_session_;
  if (!session.model.Submit(std::move(prompt))) {
    UpdatePromptDialog();
    return;
  }
  session.request.prompt = session.model.prompt_utf8();
  // legacy-parity-spec §4.3: the wait runs from here, while the request is
  // queued as well as after it is sent.
  session.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(session.wait_ms);
  bool queued = false;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    // A lost Host is answered at once; the reconnect after the TIP dropped
    // the connection itself is waited for (DEV-2084).
    if (!IpcHostUnavailable() || ipc_reconnect_after_own_drop_) {
      session.generation = ++ipc_transform_generation_;
      ipc_transform_request_ = TransformRequest{session.generation, session.request,
                                                NewTraceIdNoThrow(), session.deadline};
      queued = true;
    }
  }
  if (!queued) {
    session.model.OnResponse(std::nullopt, PromptFailure::NoAnswer);
    UpdatePromptDialog();
    return;
  }
  ipc_cv_.notify_one();
  LogMagicConversion("submitted");
  UpdatePromptDialog();
  prompt_dialog_.ScheduleCheck(static_cast<UINT>(session.wait_ms + kTransformCheckGraceMs));
}

void TextService::ApplyTransformOutcome() {
  std::optional<TransformOutcome> outcome;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    outcome = std::exchange(transform_outcome_, std::nullopt);
  }
  if (!magic_session_) return;
  // An answer for a closed window, or an earlier request, is dropped.
  if (outcome && outcome->generation == magic_session_->generation) {
    magic_session_->model.OnResponse(outcome->response, outcome->failure);
    LogMagicConversion(magic_session_->model.CanApply() ? "answered" : "failed");
    UpdatePromptDialog();
    return;
  }
  // No answer by the deadline: the worker never sent the request (it may be
  // reconnecting), or its answer could not be posted. The window stops waiting.
  if (magic_session_->model.view().state != PromptDialogState::Waiting) return;
  const auto due = magic_session_->deadline + std::chrono::milliseconds(kTransformCheckGraceMs);
  const auto now = std::chrono::steady_clock::now();
  if (now < due) {
    // A timer may come a tick early: it is set again for the rest.
    const auto rest = std::chrono::duration_cast<std::chrono::milliseconds>(due - now).count();
    prompt_dialog_.ScheduleCheck(static_cast<UINT>(rest) + 1);
    return;
  }
  {
    // A later answer to the request is one for an earlier generation.
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    magic_session_->generation = ++ipc_transform_generation_;
    ipc_transform_request_.reset();
  }
  magic_session_->model.OnResponse(std::nullopt, PromptFailure::TimedOut);
  LogMagicConversion("timed_out");
  UpdatePromptDialog();
}

void TextService::ApplyMagicConversion() {
  if (!magic_session_ || !magic_session_->range || !magic_session_->model.CanApply()) return;
  Microsoft::WRL::ComPtr<ITfRange> range = magic_session_->range;
  std::wstring original = magic_session_->original;
  const bool tip_selected = magic_session_->tip_selected;
  std::wstring replacement = Utf8ToWide(magic_session_->model.result_utf8());
  // The window goes first, so the application has the focus back when the
  // replacement runs (legacy-parity-spec §4.6).
  CancelMagicConversion();
  if (replacement.empty()) return LogMagicConversion("encode_failed");
  // The session may run after this service is gone: it captures nothing of it.
  const auto done = [](HRESULT result) {
    LogMagicConversion(SUCCEEDED(result)             ? "applied"
                       : result == TF_E_NOCONVERSION ? "text_changed"
                                                     : "apply_failed",
                       result);
    // The text is left as it was; a beep says nothing was replaced.
    if (FAILED(result)) MessageBeep(MB_OK);
  };
  // Chromium would write to the page's caret instead of a range the TIP
  // selected (proofread-view-spec §2.6).
  const HRESULT hr =
      tip_selected
          ? RequestCandidateReplacement(
                range.Get(), client_id_, std::move(original), std::move(replacement),
                [] { return true; }, [done](HRESULT result, TfEditCookie) { done(result); },
                range.Get(), kMaxTransformSelectionUnits)
          : RequestSelectedTextReplacement(range.Get(), client_id_, std::move(original),
                                           std::move(replacement), done);
  if (FAILED(hr)) {
    LogMagicConversion("apply_failed", hr);
    MessageBeep(MB_OK);
  }
}

void TextService::CancelMagicConversion() {
  if (magic_session_) {
    // The worker sees a newer generation and cancels a request in flight.
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      ++ipc_transform_generation_;
      ipc_transform_request_.reset();
    }
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      transform_outcome_.reset();
    }
    magic_session_.reset();
  }
  prompt_dialog_.Close();
}

void TextService::DiscardPromptInput() {
  if (!prompt_dialog_.IsOpen()) return;
  // Input carried from the application's field and not shown here yet goes back
  // to that field, which the lifecycle cleanup does (DEV-1928).
  if (CarriesUnshownInput()) return;
  // The window the context writes to tells whose input this is. The identity of
  // the context does not: an application without TSF support shares the
  // thread's default context with the prompt field.
  Microsoft::WRL::ComPtr<ITfContextView> view;
  HWND window = nullptr;
  if (!active_context_) return;
  // A failed log must not stop the rest of Deactivate.
  const auto warn = [](const char* event) noexcept {
    try {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, event);
    } catch (...) {
    }
  };
  if (FAILED(active_context_->GetActiveView(&view)) || !view || FAILED(view->GetWnd(&window)) ||
      !window) {
    // Whose input it is stays unknown, so it is kept as the application's.
    warn("prompt_input_window_unknown");
    return;
  }
  if (!prompt_dialog_.Contains(window)) return;
  // A step that throws is logged and passed over: the composition is still let
  // go, the text still dropped, and the rest of Deactivate still runs. The
  // queries are left to the lifecycle cleanup, which cancels them once the
  // worker has stopped.
  const auto guarded = [](auto&& step) noexcept {
    try {
      step();
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("TextService::DiscardPromptInput", E_OUTOFMEMORY);
    } catch (...) {
      LogComBoundaryException("TextService::DiscardPromptInput", E_FAIL);
    }
  };
  guarded([&] { ClearCandidateStateForLifecycle(); });
  bool ended = composition_ == nullptr;
  if (!ended) guarded([&] { ended = DiscardShownFirstKey(active_context_); });
  discarding_first_key_composition_ = false;
  if (!ended) {
    // The field gave no lock, or did not end the composition. The host ends it
    // with the window; detached here, its text is not taken for input to put back.
    warn("prompt_input_discard_incomplete");
    if (composition_) {
      core::EtwLogger::LogCompositionEnd(etw_composition_length_, false);
      composition_->Release();
      composition_ = nullptr;
      UnadviseCompositionMouseSink();
    }
  }
  guarded([&] { ClearTextStateForLifecycle(); });
}

bool TextService::SendTransformSelectedText(const TransformRequest& request, uint64_t& next_id) {
  AZOOKEY_ASSERT_IPC_THREAD();
  using namespace azookey::ipc;
  const auto stale = [&] {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    return ipc_stop_.load() || ipc_transform_generation_ != request.generation;
  };
  const auto finish = [&](std::optional<TransformSelectedTextResponse> response,
                          PromptFailure failure) {
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      transform_outcome_ = TransformOutcome{request.generation, std::move(response), failure};
    }
    candidate_ui_.PostCandidatesReady();
  };
  if (stale()) return true;
  // The window's wait ran while the request was queued; a reconnect may have
  // reached a Host that does not advertise the type (ai-backend-spec section 4.1).
  if (std::chrono::steady_clock::now() >= request.deadline) {
    finish(std::nullopt, PromptFailure::TimedOut);
    return true;
  }
  if (!ipc_host_transform_selected_text_.load(std::memory_order_relaxed)) {
    finish(std::nullopt, PromptFailure::NoAnswer);
    return true;
  }
  Envelope envelope;
  envelope.request_id = next_id++;
  envelope.trace_id = request.trace_id;
  envelope.type = MessageType::TransformSelectedText;
  envelope.payload_json = BuildTransformSelectedTextRequest(request.request);
  if (!ipc_client_.Send(envelope)) {
    finish(std::nullopt, PromptFailure::NoAnswer);
    return false;
  }
  // The Host serves a connection in order, so a request no one waits for is
  // canceled and the connection dropped rather than left to block it. The
  // reconnect that follows is the TIP's own (DEV-2084).
  const auto drop_to_cancel = [&] {
    SendCancelOutOfBand(envelope.request_id, envelope.trace_id);
    {
      std::lock_guard<std::mutex> lock(ipc_mtx_);
      ipc_reconnect_after_own_drop_ = true;
    }
    ipc_client_.Disconnect();
  };
  const auto deadline = request.deadline;
  while (std::chrono::steady_clock::now() < deadline && ipc_client_.IsConnected()) {
#ifdef AZOOKEY_TSF_TESTING
    if (transform_deadline_expire_for_test_.exchange(false)) break;
#endif
    if (stale()) {
      drop_to_cancel();
      return false;
    }
    auto response = ipc_client_.ReceiveWithTimeout(50, deadline);
    if (!response) continue;
    // A response to a request this one does not wait for is dropped
    // (ai-backend-spec section 4.1).
    if (response->request_id != envelope.request_id ||
        response->type != MessageType::TransformSelectedText)
      continue;
    NoteHostResponded();
    auto parsed = ParseTransformSelectedTextResponse(response->payload_json);
    const PromptFailure failure = parsed ? PromptFailure::None : PromptFailure::NoAnswer;
    finish(std::move(parsed), failure);
    return true;
  }
  const bool connected = ipc_client_.IsConnected();
  if (connected) {
    ipc_client_.FinishTraceRequest(envelope.request_id, core::EtwResult::Timeout);
    drop_to_cancel();
  }
  finish(std::nullopt, connected ? PromptFailure::TimedOut : PromptFailure::NoAnswer);
  return false;
}

// Either way the connection is no longer the one the TIP dropped itself. When
// the reconnect after that drop fails, the prompt window's queued request gets
// the no-answer message now, not at its deadline (legacy-parity-spec §4.3).
// Any other failed attempt keeps it: a restarting Host may still come back.
void TextService::FinishReconnectAttempt(bool established) {
  AZOOKEY_ASSERT_IPC_THREAD();
  std::optional<TransformRequest> unsent;
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    const bool after_own_drop = std::exchange(ipc_reconnect_after_own_drop_, false);
    // The batch Space and Enter go back to treating the Host as lost, or not,
    // by the state alone (DEV-2140).
    ipc_reconnect_after_batch_drop_ = false;
    if (!established && after_own_drop)
      unsent = std::exchange(ipc_transform_request_, std::nullopt);
  }
  if (!unsent) return;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    transform_outcome_ =
        TransformOutcome{unsent->generation, std::nullopt, PromptFailure::NoAnswer};
  }
  candidate_ui_.PostCandidatesReady();
}

bool TextService::BatchHostUnavailable() {
  // Under ipc_mtx_: Ready clears ipc_host_unavailable_ before the reconnect
  // clears the mark, so a set flag without the mark is a Host really lost.
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return IpcHostUnavailable() && !ipc_reconnect_after_batch_drop_;
}

HRESULT TextService::StartSelectionReconversion(ITfContext* context,
                                                const std::wstring* expected_surface,
                                                ITfRange* expected_range,
                                                std::vector<std::wstring> suggestions) {
  if (!context || composition_ || !preedit_kana_.empty()) {
    LogReconversion("start", context ? "composing" : "no_context");
    return S_FALSE;
  }
  if (ResolvePrivacy(context, false).secure) {
    LogReconversion("start", "secure");
    return S_FALSE;
  }
  auto* function = new (std::nothrow) ReconversionFunction(client_id_, {});
  if (!function) return E_OUTOFMEMORY;
  ITfRange* range = nullptr;
  std::wstring surface;
  const HRESULT hr = function->CaptureSelection(context, &range, surface, expected_range,
                                                proofread_left_range_.Get());
  function->Release();
  if (FAILED(hr)) {
    LogReconversion("start", "capture_failed", hr);
    return hr == TF_E_NOCONVERSION ? S_FALSE : hr;
  }
  if (expected_surface && surface != *expected_surface) {
    LogReconversion("start", "surface_mismatch");
    range->Release();
    return S_FALSE;
  }
  const std::string utf8 = WideToUtf8(surface);
  if (utf8.empty()) {
    LogReconversion("start", "encode_failed");
    range->Release();
    return S_FALSE;
  }
  if (reconversion_range_ && surface == reconversion_surface_ &&
      SameComIdentity(context, reconversion_cache_context_)) {
    LogReconversion("start", "already_open");
    range->Release();
    return S_OK;
  }
  std::vector<std::wstring> cached_candidates;
  std::string cached_reading;
  bool prefetch_completed = false;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    if (SameComIdentity(context, reconversion_cache_context_) &&
        surface == reconversion_cache_surface_) {
      cached_candidates = reconversion_cache_candidates_;
      cached_reading = reconversion_cache_reading_;
    }
    prefetch_completed =
        reconversion_result_ && reconversion_result_->generation == reconversion_generation_.load();
  }
  // An empty completed prefetch must be retried rather than adopted as in-flight work.
  const bool adopt_prefetch = cached_candidates.empty() && !prefetch_completed &&
                              !reconversion_range_ && surface == reconversion_prefetch_surface_ &&
                              SameComIdentity(context, reconversion_cache_context_);
  if (adopt_prefetch) {
    LogReconversion("start", "adopt_prefetch");
    reconversion_range_ = range;
    reconversion_surface_ = std::move(surface);
    reconversion_suggestions_ = std::move(suggestions);
    return S_OK;
  }
  // A mark still standing here is over the selection just captured.
  ClearReconversionState(/*keep_mark=*/true);
  reconversion_range_ = range;
  reconversion_surface_ = std::move(surface);
  reconversion_suggestions_ = std::move(suggestions);
  if (reconversion_cache_context_) reconversion_cache_context_->Release();
  reconversion_cache_context_ = context;
  reconversion_cache_context_->AddRef();
  if (!cached_candidates.empty()) {
    LogReconversion("start", "cached", S_OK, cached_candidates.size());
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      reconversion_result_ =
          ReconversionResult{reconversion_generation_, reconversion_surface_,
                             std::move(cached_candidates), std::move(cached_reading)};
    }
    ShowReconversionResult();
    return S_OK;
  }
  {
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    ipc_reconversion_request_ =
        ReconversionRequest{reconversion_generation_, utf8, CurrentActionTraceId()};
  }
  ipc_cv_.notify_one();
  LogReconversion("start", "requested");
  return S_OK;
}

void TextService::OnCandidateClicked(int idx) {
  StateAfter state_after{*this};
  if (reconversion_list_) {
    if (idx < 0) return;
    // The window highlights the clicked row by itself; the TIP's selection,
    // which Enter uses, follows here and returns if the replacement fails.
    // While a choice is queued, the click is ignored and the highlight returns.
    const int before = candidate_ui_.GetSelected();
    (void)candidate_ui_.SetSelection(reconversion_select_pending_ ? before : idx);
    (void)CompleteReconversionSelection(static_cast<size_t>(idx), /*click=*/true, before);
    return;
  }
  // Segment-editing-spec §5.2: the list left in the window while the first
  // segment's candidates are awaited is not that segment's, so a click there
  // does nothing and the highlight stays.
  if (AwaitingSegmentCandidates()) {
    (void)candidate_ui_.SetSelection(selected_candidate_idx_);
    return;
  }
  if (core_input_active_ && input_state_.kind() == core::InputStateKind::Selecting &&
      active_context_) {
    // The window draws only the current page, so the clicked row is on it; its
    // place there is the digit (legacy-parity-spec §1.4). The window keeps nine
    // to a page, the split the core reads from an empty page_starts.
    core::UserActionEvent event;
    event.action = core::UserAction::SelectByDigit;
    const size_t clicked = static_cast<size_t>(std::max(idx, 0));
    const size_t count = input_state_.candidates().size();
    event.digit = static_cast<int>(clicked - core::CandidatePageAt(clicked, count).begin + 1);
    // A row off the core's current page would commit another candidate.
    if (core::CandidateByDigit(input_state_.selected_index(), event.digit, count) != clicked)
      return;
    try {
      auto result = input_state_.HandleEvent(event);
      core_commit_selected_index_ = static_cast<size_t>(idx);
      ApplyInputStateResult(active_context_, std::move(result));
    } catch (...) {
      core_action_in_progress_ = false;
    }
    core_commit_selected_index_.reset();
    return;
  }
  selected_candidate_idx_ = idx;
  if (active_context_) CommitSelected(active_context_);
}

HRESULT TextService::OnCandidateListBehavior(CandidateListBehavior behavior, int idx) {
  StateAfter state_after{*this};
  try {
    if (reconversion_list_) {
      // The list's keys: ↑↓ move the highlight, Enter replaces the range with
      // it and Esc closes the list.
      if (behavior == CandidateListBehavior::SetSelection) return candidate_ui_.SetSelection(idx);
      if (behavior == CandidateListBehavior::Abort) {
        ClearReconversionState();
        return S_OK;
      }
      const HRESULT hr = CompleteReconversionSelection(
          static_cast<size_t>(std::max(0, candidate_ui_.GetSelected())));
      return FAILED(hr) ? hr : S_OK;
    }
    // A commit waiting for its retry closed the list; the next key retries it.
    if (committing_) return E_FAIL;
    if (behavior == CandidateListBehavior::Abort && !ShowsSelectedCoreCandidate())
      return AbortTipCandidateList(active_context_);
    if (behavior == CandidateListBehavior::Abort) {
      if (!active_context_) return E_FAIL;
      // Esc cancels the whole input (DEV-1649), at once and with the held keys
      // dropped while the first segment's candidates are awaited
      // (segment-editing-spec §5.2).
      window_waiting_keys_.clear();
      core::UserActionEvent cancel;
      cancel.action = core::UserAction::Cancel;
      const HRESULT hr = ApplyInputStateResult(active_context_, input_state_.HandleEvent(cancel));
      if (FAILED(hr)) return hr;
      if (input_state_.kind() == core::InputStateKind::Idle) {
        ResetTypoTracking();
        pending_undo_correction_.reset();
      }
      return S_OK;
    }
    // Segment-editing-spec §5.2: the list left from before the resize is not
    // the first segment's, so the call is consumed and the highlight stays.
    if (AwaitingSegmentCandidates()) {
      if (behavior == CandidateListBehavior::SetSelection)
        (void)candidate_ui_.SetSelection(selected_candidate_idx_);
      return S_OK;
    }
    if (!active_context_) return E_FAIL;
    if (ShowsSelectedCoreCandidate()) {
      // Not the digit of a click: an app's pages need not be nine long. The
      // core commits only the first segment while it is resized (§4), and the
      // remaining reading follows the settings of now, as after Enter.
      input_state_ =
          input_state_.WithLiveConversion(local_settings_.LiveConversionSnapshot())
              .WithPunctuationConversion(local_settings_.PunctuationConversionSnapshot());
      core::UserActionEvent commit;
      commit.action = core::UserAction::Commit;
      return ApplyInputStateResult(active_context_,
                                   behavior == CandidateListBehavior::SetSelection
                                       ? input_state_.SelectCandidate(static_cast<size_t>(idx))
                                       : input_state_.HandleEvent(commit));
    }
    if (behavior == CandidateListBehavior::Finalize) return CommitSelected(active_context_);
    // The TIP's own lists move as ↑↓ do; the emoji list leaves its query shown.
    const int previous = selected_candidate_idx_;
    if (const HRESULT hr = candidate_ui_.SetSelection(idx); FAILED(hr)) return hr;
    selected_candidate_idx_ = candidate_ui_.GetSelected();
    if (emoji_mode_ == EmojiMode::Listing) return S_OK;
    const HRESULT hr = RequestPreeditUpdate(active_context_);
    if (hr == E_OUTOFMEMORY) {
      (void)candidate_ui_.SetSelection(previous);
      selected_candidate_idx_ = previous;
    }
    return FAILED(hr) ? hr : S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("TextService::OnCandidateListBehavior", E_OUTOFMEMORY);
    core_action_in_progress_ = false;
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("TextService::OnCandidateListBehavior", E_FAIL);
    core_action_in_progress_ = false;
    return E_FAIL;
  }
}

HRESULT TextService::AbortTipCandidateList(ITfContext* context) {
  if (!context || !candidate_ui_.IsShowing()) return E_FAIL;
  if (emoji_mode_ == EmojiMode::Listing) {
    // Back to the query (HandleEmojiKey).
    CancelPendingQueriesForLifecycle();
    ClearCandidateStateForLifecycle();
    emoji_mode_ = EmojiMode::Collecting;
    return S_OK;
  }
  // As with Esc, an allocation failure of the preedit update puts the list and
  // the input back, with all that ClearBatchState drops; any other failure
  // leaves them closed.
  struct Previous {
    std::string preedit;
    core::RomajiKanaConverter romaji;
    int selected{0};
    std::vector<TipCandidate> shown;
    std::string live_reading;
    std::string live_surface;
    std::vector<TipCandidate> cached;
    bool show_pending{false};
    bool batch_learning_allowed{true};
    std::vector<ipc::BatchConversionSegment> batch_segments;
    std::wstring batch_notice;
    std::vector<size_t> segment_selections;
    size_t segment_cursor{0};
    EmojiMode emoji_mode{EmojiMode::Inactive};
    std::string batch_raw_romaji;
    std::string english_raw_romaji;
    std::shared_ptr<const core::CustomRomajiTable> batch_romaji_table;
    bool batch_query_in_progress{false};
  } previous;
  previous.preedit = preedit_kana_;
  previous.romaji = romaji_;
  previous.selected = selected_candidate_idx_;
  previous.shown = shown_candidates_;
  previous.live_reading = live_display_reading_;
  previous.live_surface = live_display_surface_;
  {
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    previous.cached = candidates_;
    previous.show_pending = candidate_window_show_pending_;
  }
  previous.batch_learning_allowed = batch_learning_allowed_;
  previous.batch_segments = shown_batch_segments_;
  previous.batch_notice = shown_batch_notice_;
  previous.segment_selections = batch_segment_selections_;
  previous.segment_cursor = batch_segment_cursor_;
  previous.emoji_mode = emoji_mode_;
  previous.batch_raw_romaji = batch_raw_romaji_;
  previous.english_raw_romaji = english_raw_romaji_;
  previous.batch_romaji_table = batch_romaji_table_;
  previous.batch_query_in_progress = batch_query_in_progress_;
  const auto clear_live_display = [this] {
    live_display_reading_.clear();
    live_display_surface_.clear();
    live_display_segments_.clear();
    live_display_auto_punctuation_ = false;
    live_carries_.clear();
  };
  // Batch conversion's first Esc closes the window and keeps the reading;
  // every other window is cancelled with its input in one press.
  const bool batch = BatchRomajiEnabled();
  candidate_ui_.EndUI();
  selected_candidate_idx_ = 0;
  if (batch) {
    clear_live_display();
  } else {
    shown_candidates_.clear();
    preedit_kana_.clear();
    romaji_.Reset();
    ClearBatchState();
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidates_.clear();
    candidate_window_show_pending_ = false;
  }
  if (RequestPreeditUpdate(context) == E_OUTOFMEMORY) {
    preedit_kana_ = std::move(previous.preedit);
    romaji_ = std::move(previous.romaji);
    selected_candidate_idx_ = previous.selected;
    shown_candidates_ = std::move(previous.shown);
    live_display_reading_ = std::move(previous.live_reading);
    live_display_surface_ = std::move(previous.live_surface);
    live_carries_.clear();
    {
      std::lock_guard<std::mutex> lk(candidates_mtx_);
      candidates_ = std::move(previous.cached);
      candidate_window_show_pending_ = previous.show_pending;
    }
    batch_learning_allowed_ = previous.batch_learning_allowed;
    shown_batch_segments_ = std::move(previous.batch_segments);
    shown_batch_notice_ = std::move(previous.batch_notice);
    batch_segment_selections_ = std::move(previous.segment_selections);
    batch_segment_cursor_ = previous.segment_cursor;
    emoji_mode_ = previous.emoji_mode;
    batch_raw_romaji_ = std::move(previous.batch_raw_romaji);
    english_raw_romaji_ = std::move(previous.english_raw_romaji);
    batch_romaji_table_ = std::move(previous.batch_romaji_table);
    batch_query_in_progress_ = previous.batch_query_in_progress;
    if (!shown_candidates_.empty())
      (void)candidate_ui_.BeginUI(thread_mgr_, CompositionAnchorRect(),
                                  BuildCandidateViews(shown_candidates_), selected_candidate_idx_,
                                  shown_batch_notice_);
    return E_OUTOFMEMORY;
  }
  if (batch) return S_OK;
  ResetTypoTracking();
  // First: a worker freed by the cancel would go on to an unsent prediction.
  ClearPrediction();
  CancelPendingQueriesForLifecycle();
  {
    // The answer may have come in during the update above (DEV-2684).
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidates_.clear();
  }
  clear_live_display();
  return S_OK;
}

HRESULT TextService::CompleteReconversionSelection(size_t index, bool click,
                                                   int restore_selection) {
  if (!reconversion_list_) return S_FALSE;
  const std::string_view stage = click ? "select_click" : "select_key";
  // One replacement per list: a second choice while the first is queued
  // would replace the range again once the application runs both.
  if (reconversion_select_pending_) {
    LogReconversion(stage, "busy", S_OK, index);
    return S_FALSE;
  }
  const auto restore = [this, restore_selection] {
    if (restore_selection >= 0) (void)candidate_ui_.SetSelection(restore_selection);
  };
  if (!reconversion_range_ || index >= reconversion_shown_candidates_.size()) {
    LogReconversion(stage, "failed", E_INVALIDARG, index);
    restore();
    return E_INVALIDARG;
  }
  const uint64_t generation = reconversion_generation_;
  Microsoft::WRL::ComPtr<ITfRange> range(reconversion_range_);
  // The session may run later, after the state below has changed, so what
  // the replacement and the correction need is copied first. The correction
  // copy is best effort: an allocation failure loses only the correction.
  std::optional<ReconversionCorrection> correction;
  Microsoft::WRL::ComPtr<ITfContext> context;  // The reconverted range's.
  // A batch correction suggestion is model text: it replaces the range and is
  // not learned.
  const bool learnable = index < reconversion_shown_origins_.size() &&
                         reconversion_shown_origins_[index] == ReconversionOrigin::Host;
  std::wstring original;
  std::wstring replacement;
  try {
    original = reconversion_surface_;
    replacement = reconversion_shown_candidates_[index];
  } catch (...) {
    LogReconversion(stage, "failed", E_OUTOFMEMORY, index);
    restore();
    return E_OUTOFMEMORY;
  }
  try {
    if (learnable && !replacement.empty() && replacement != original) {
      correction = ReconversionCorrection{reconversion_shown_reading_, WideToUtf8(original),
                                          WideToUtf8(replacement)};
      (void)range->GetContext(&context);
    }
  } catch (...) {
    correction.reset();
  }
  if (correction && context) {
    try {
      correction->target_observation_id =
          FindReconversionExposureId(context.Get(), range.Get(), correction->rejected);
    } catch (...) {
      // Range provenance is optional. Keep the original correction on failure.
    }
  }
  if (!reconversion_list_ || generation != reconversion_generation_ ||
      range.Get() != reconversion_range_) {
    LogReconversion(stage, "stale_generation", S_FALSE, index);
    return S_FALSE;
  }
  const bool unchanged = replacement == original;
  // Built before the choice is marked pending: an allocation failure here
  // leaves no pending state that would turn every later choice into busy.
  CandidateReplacementGuard still_wanted;
  CandidateReplacementCallback done;
  try {
    // A queued session holds the service until it runs or is dropped.
    AddRef();
    std::shared_ptr<TextService> owner(this, [](TextService* service) { service->Release(); });
    still_wanted = [owner, generation, range] {
      return owner->reconversion_select_pending_ && generation == owner->reconversion_generation_ &&
             range.Get() == owner->reconversion_range_;
    };
    done = [owner, generation, range, click, index, restore_selection, unchanged, correction,
            context](HRESULT replace_hr, TfEditCookie cookie) {
      owner->FinishReconversionSelection(generation, range.Get(), click, index, restore_selection,
                                         unchanged, replace_hr, correction, context.Get(), cookie);
    };
  } catch (...) {
    LogReconversion(stage, "failed", E_OUTOFMEMORY, index);
    restore();
    return E_OUTOFMEMORY;
  }
  reconversion_select_pending_ = true;
  // A mark that still stands is what the text is replaced in, also while the
  // application holds its end back: a second composition must not cover it.
  std::shared_ptr<TipRangeComposition> mark;
  Microsoft::WRL::ComPtr<ITfContext> target;
  (void)range->GetContext(&target);
  for (auto* held : {&proofread_mark_, &proofread_mark_ending_})
    if (!mark && *held && SameComIdentity((*held)->context(), target.Get()))
      mark = std::exchange(*held, nullptr);
  if (mark && !mark->alive()) {
    (void)TipRangeComposition::RequestEnd(mark, client_id_);  // Only logs and lets go.
    mark.reset();
  }
  const HRESULT hr = RequestCandidateReplacement(
      range.Get(), client_id_, std::move(original), std::move(replacement), std::move(still_wanted),
      std::move(done), proofread_selection_.Get(), kMaxReconversionUnits, mark);
  // Where even the end was refused, the next key or focus change tries again.
  if (mark && mark->standing())
    (hr == TF_S_ASYNC ? proofread_mark_ending_ : proofread_mark_) = mark;
  if (hr == TF_S_ASYNC) {
    // Still pending unless the state was cleared meanwhile.
    if (reconversion_select_pending_) LogReconversion(stage, "queued", hr, index);
    return hr;
  }
  if (FAILED(hr)) {
    reconversion_select_pending_ = false;
    LogReconversion(stage, "failed", hr, index);
    restore();
  }
  return hr;
}

void TextService::FinishReconversionSelection(
    uint64_t generation, ITfRange* range, bool click, size_t index, int restore_selection,
    bool unchanged, HRESULT hr, const std::optional<ReconversionCorrection>& correction,
    ITfContext* correction_context, TfEditCookie cookie) {
  const std::string_view stage = click ? "select_click" : "select_key";
  // A queued session can run after Esc, another key, a selection change or
  // Deactivate closed this list; the text was left alone then.
  if (!reconversion_select_pending_ || generation != reconversion_generation_ ||
      range != reconversion_range_ || !reconversion_list_) {
    LogReconversion(stage, "stale_generation", hr, index);
    return;
  }
  reconversion_select_pending_ = false;
  if (FAILED(hr)) {
    LogReconversion(stage, "failed", hr, index);
    // The list stays open, highlighting the candidate Enter would choose.
    if (restore_selection >= 0) (void)candidate_ui_.SetSelection(restore_selection);
    return;
  }
  LogReconversion(stage, unchanged ? "unchanged" : "replaced", hr, index);
  // Choosing another candidate corrects the earlier commit (user-learning-
  // enhancement-spec §4.1). The correction is its learning event, so the pair
  // is not Forget's to name, and Ctrl+Shift+Backspace must not reach an older
  // pair past it either (spec §7.2). Nor is it a commit to undo
  // (commit-undo-spec §4.1).
  last_learned_commit_pairs_.clear();
  undo_target_.reset();
  DropCommitUndoTarget("reconversion");
  if (correction && correction_context) {
    try {
      std::optional<std::string> target;
      if (reconversion_exposure_target_ &&
          correction->target_observation_id == reconversion_exposure_target_->observation_id)
        target = correction->target_observation_id;
      // This runs inside the replacement session: privacy is read with its cookie.
      PostCommitCorrection(correction_context, ipc::kCorrectionKindReconvert, correction->reading,
                           correction->rejected, correction->selected, cookie, std::move(target));
    } catch (...) {
    }
  }
  if (!unchanged) reconversion_exposure_target_.reset();
  ClearReconversionState();
}

void TextService::ShowReconversionResult() {
  std::optional<ReconversionResult> result;
  {
    std::lock_guard<std::mutex> lock(candidates_mtx_);
    result = std::move(reconversion_result_);
    reconversion_result_.reset();
  }
  // A result without an open range still completes the prefetch.
  if (result && result->generation == reconversion_generation_)
    reconversion_prefetch_surface_.clear();
  if (!result) return;
  if (!reconversion_range_ || result->generation != reconversion_generation_ ||
      result->surface != reconversion_surface_) {
    // Without an open range this is a completed prefetch, cached for a later request.
    std::string_view reason = "surface_mismatch";
    if (!reconversion_range_) {
      reason = "prefetch_cached";
    } else if (result->generation != reconversion_generation_) {
      reason = "stale_generation";
    }
    LogReconversion("show", reason, S_OK, result->candidates.size());
    return;
  }
  // proofread-view-spec §2: a batch correction finding's suggestions join as text after the
  // Host's first candidate, so the default choice stays the Host's. One equal
  // to the original or to a Host candidate is dropped and the Host's stays
  // where it was. Only this list carries them; the cache keeps the Host's.
  std::vector<std::wstring> values;
  std::vector<ReconversionOrigin> origins;
  {
    const auto& host = result->candidates;
    std::vector<std::wstring> suggestions;
    for (const auto& suggestion : reconversion_suggestions_) {
      if (suggestion.empty() || suggestion == result->surface ||
          std::find(host.begin(), host.end(), suggestion) != host.end() ||
          std::find(suggestions.begin(), suggestions.end(), suggestion) != suggestions.end())
        continue;
      suggestions.push_back(suggestion);
    }
    const size_t lead = host.empty() ? 0 : 1;
    values.reserve(host.size() + suggestions.size());
    values.insert(values.end(), host.begin(), host.begin() + lead);
    origins.assign(lead, ReconversionOrigin::Host);
    for (auto& suggestion : suggestions) {
      values.push_back(std::move(suggestion));
      origins.push_back(ReconversionOrigin::Suggestion);
    }
    values.insert(values.end(), host.begin() + lead, host.end());
    origins.resize(values.size(), ReconversionOrigin::Host);
  }
  if (values.empty()) {
    LogReconversion("show", "empty_candidates");
    ClearReconversionState();
    return;
  }
  auto* function = new (std::nothrow) ReconversionFunction(
      client_id_, [expected = result->surface, values](ITfRange*, const std::wstring& surface,
                                                       std::vector<std::wstring>& out) {
        if (surface != expected) return TF_E_NOCONVERSION;
        out = values;
        return S_OK;
      });
  if (!function) {
    ClearReconversionState();
    return;
  }
  // The Host replies outside any application callback, where Word refuses a
  // synchronous lock (DEV-1652), so the range is reread in a session TSF may
  // queue. The provider still compares the reread surface with the request's.
  AddRef();
  auto owner = std::shared_ptr<TextService>(this, [](TextService* service) { service->Release(); });
  Microsoft::WRL::ComPtr<ITfRange> range(reconversion_range_);
  const uint64_t generation = reconversion_generation_;
  const HRESULT hr = function->RequestReconversion(
      reconversion_range_,
      [owner, range, generation, values = std::move(values), origins = std::move(origins),
       reading = std::move(result->reading)](HRESULT list_hr, ITfCandidateList* list,
                                             const ReconversionTextExtent& extent) {
        owner->ShowReconversionList(generation, range.Get(), list_hr, list, values, origins,
                                    reading, extent);
      });
  function->Release();
  if (hr == TF_S_ASYNC) {
    LogReconversion("show", "deferred");
  } else if (FAILED(hr) && generation == reconversion_generation_) {
    LogReconversion("show", "list_failed", hr);
    ClearReconversionState();
  }
}

void TextService::ShowReconversionList(uint64_t generation, ITfRange* range, HRESULT hr,
                                       ITfCandidateList* list, std::vector<std::wstring> values,
                                       std::vector<ReconversionOrigin> origins, std::string reading,
                                       const ReconversionTextExtent& extent) {
  // A queued session can run after the selection, context or service moved on.
  if (generation != reconversion_generation_ || range != reconversion_range_ ||
      reconversion_list_) {
    LogReconversion("show", "stale_generation", hr);
    return;
  }
  if (FAILED(hr) || !list) {
    LogReconversion("show", "list_failed", hr);
    ClearReconversionState();
    return;
  }
  std::vector<CandidateViewItem> items;
  items.reserve(values.size());
  // Plain text rows; a suggestion gets no description of its own.
  for (const auto& value : values) items.push_back({value, L""});
  // DEV-1937: the range's bottom-left, as a composition anchors. Without an
  // extent the caret, then the cursor, stand in; never the point an earlier
  // composition cached, which lies elsewhere in the document.
  const CaretAnchor anchor =
      ResolveCurrentCaretAnchor(extent.valid ? &extent.rect : nullptr, extent.window);
  // DEV-2104: the window flips over the range's extent, measured like a
  // composition's; a caret rect at the anchor point stands in without one.
  RECT anchor_rect{};
  if (!extent.valid || !azookey::tsf::ResolveCaretRect(CurrentCaretWin32Api(), extent.rect,
                                                       extent.window, &anchor_rect))
    anchor_rect = CaretRectFromAnchor(CurrentCaretWin32Api(), anchor.point);
  const HRESULT ui_hr = candidate_ui_.BeginUI(thread_mgr_, anchor_rect, items, 0);
  if (FAILED(ui_hr)) {
    LogReconversion("show", "ui_failed", ui_hr);
    ClearReconversionState();
    return;
  }
  list->AddRef();
  reconversion_list_ = list;
  reconversion_shown_reading_ = std::move(reading);
  reconversion_shown_origins_ = std::move(origins);
  reconversion_shown_candidates_ = std::move(values);
  LogReconversion("show", "shown", S_OK, items.size());
}

POINT TextService::CandidateAnchorPoint() {
  if (caret_pt_valid_) return caret_pt_;
  const CaretAnchor anchor = ResolveCurrentCaretAnchor(nullptr);
  caret_pt_ = anchor.point;
  caret_pt_valid_ = anchor.valid;
  return caret_pt_;
}

bool TextService::ShowCandidateWindowFromCache() {
  StateAfter state_after{*this};
  // Segment-editing-spec §5.2: the window shown waits for the first segment's list.
  if (AwaitingSegmentCandidates()) return ApplySegmentCandidatesFromCache();
  if (core_input_active_ && input_state_.kind() != core::InputStateKind::Idle &&
      shown_batch_segments_.empty() && emoji_mode_ == EmojiMode::Inactive) {
    if (input_state_.kind() == core::InputStateKind::Selecting ||
        input_state_.Reading() != CurrentPreeditSurface())
      return false;
    {
      std::lock_guard<std::mutex> lock(candidates_mtx_);
      // Any candidates-ready notification (prediction, live conversion) lands
      // here. While the window query is outstanding there is no answer yet, and
      // treating the empty cache as one would end the wait for good (DEV-1653).
      if (input_state_.awaiting_candidates() && candidate_window_show_pending_ &&
          candidates_.empty())
        return false;
      candidate_window_show_pending_ = false;
    }
    auto result = input_state_.HandleCandidatesArrived(CoreCandidatesFromCache());
    const bool opens_candidates = !result.actions.empty();
    return SUCCEEDED(ApplyInputStateResult(active_context_, std::move(result))) && opens_candidates;
  }
  if (CurrentPreeditSurface().empty() || candidate_ui_.IsShowing()) {
    std::lock_guard<std::mutex> lk(candidates_mtx_);
    candidate_window_show_pending_ = false;
    return false;
  }

  std::vector<TipCandidate> snapshot;
  std::vector<ipc::BatchConversionSegment> batch_segments;
  std::wstring batch_notice;
  const std::string reading = CurrentPreeditSurface();
  // DEV-2982: the document keeps showing it when the window does not open.
  auto closed_selection = KeptClosedSelection();
  {
    std::scoped_lock lk(candidates_mtx_, ipc_mtx_);
    if (!candidate_window_show_pending_) return false;
    // The legacy Space path (English candidates, rewriters) waits for its
    // window query the same way: a notification that lands first must not end
    // the wait (DEV-1660, the core branch's DEV-1653 guard).
    if (candidates_.empty() && !ipc_pending_live_ && !ipc_pending_is_batch_ &&
        ipc_pending_emoji_trigger_.empty() && ipc_pending_reading_ == reading)
      return false;
    candidate_window_show_pending_ = false;
    if (candidates_.empty()) return false;
    snapshot = candidates_;
    batch_segments = cached_batch_segments_;
    batch_notice = cached_batch_notice_;
  }

  const auto items = BuildCandidateViews(snapshot);
  if (items.empty()) return false;
  std::vector<size_t> segment_selections(batch_segments.size(), 0);

  // The closed selection goes only once all that can throw is built.
  shown_candidates_ = std::move(snapshot);
  closed_selection_reading_.reset();
  shown_batch_segments_ = std::move(batch_segments);
  shown_batch_notice_ = std::move(batch_notice);
  batch_segment_selections_ = std::move(segment_selections);
  batch_segment_cursor_ = 0;
  batch_query_in_progress_ = false;
  selected_candidate_idx_ = 0;
  const RECT anchor = CompositionAnchorRect();
  const HRESULT begin_hr =
      candidate_ui_.BeginUI(thread_mgr_, anchor, items, 0, shown_batch_notice_);
  if (FAILED(begin_hr)) {
    RestoreClosedSelection(std::move(closed_selection));
    return false;
  }
  if (emoji_mode_ == EmojiMode::Collecting) emoji_mode_ = EmojiMode::Listing;

  const HRESULT update_hr = active_context_ ? RequestPreeditUpdate(active_context_) : E_UNEXPECTED;
  if (FAILED(update_hr)) {
    candidate_ui_.EndUI();
    RestoreClosedSelection(std::move(closed_selection));
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "candidate_initial_preedit_update_failed");
    return false;
  }
  return true;
}

#ifdef AZOOKEY_TSF_TESTING
bool TextService::candidate_window_show_pending_for_test() {
  std::lock_guard<std::mutex> lk(candidates_mtx_);
  return candidate_window_show_pending_;
}

void TextService::set_cached_candidates_for_test(std::vector<ipc::CandidateField> candidates,
                                                 std::optional<std::string> exposure_id) {
  std::lock_guard<std::mutex> lk(candidates_mtx_);
  auto origin = exposure_id ? std::make_shared<CandidateExposureOrigin>(CandidateExposureOrigin{
                                  std::move(*exposure_id), exposure_generation_.load()})
                            : nullptr;
  candidates_ =
      BuildTipCandidates({}, std::move(candidates), false, false, false, {}, std::move(origin));
}

void TextService::set_rewritten_cached_candidates_for_test(
    const std::string& reading, std::vector<ipc::CandidateField> candidates,
    std::optional<std::string> exposure_id) {
  std::lock_guard<std::mutex> lk(candidates_mtx_);
  auto origin = exposure_id ? std::make_shared<CandidateExposureOrigin>(CandidateExposureOrigin{
                                  std::move(*exposure_id), exposure_generation_.load()})
                            : nullptr;
  candidates_ = BuildTipCandidates(reading, std::move(candidates),
                                   number_rewriter_.load(std::memory_order_relaxed),
                                   katakana_rewriter_.load(std::memory_order_relaxed),
                                   symbol_rewriter_.load(std::memory_order_relaxed),
                                   DynamicCandidates(reading), std::move(origin));
}

std::vector<ipc::CandidateField> TextService::cached_candidates_for_test() {
  std::lock_guard<std::mutex> lk(candidates_mtx_);
  return CandidateFields(candidates_);
}

std::vector<ipc::CandidateField> TextService::shown_candidates_for_test() const {
  return CandidateFields(shown_candidates_);
}

std::vector<CandidateViewItem> TextService::candidate_views_for_test(
    const std::string& reading, std::vector<ipc::CandidateField> candidates) const {
  return BuildCandidateViews(BuildTipCandidates(
      reading, std::move(candidates), number_rewriter_.load(std::memory_order_relaxed),
      katakana_rewriter_.load(std::memory_order_relaxed),
      symbol_rewriter_.load(std::memory_order_relaxed), DynamicCandidates(reading)));
}

void TextService::show_candidate_window_from_cache_for_test() { ShowCandidateWindowFromCache(); }

std::optional<ipc::CommitObservationRequest>
TextService::last_queued_commit_observation_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  for (auto it = ipc_send_queue_.rbegin(); it != ipc_send_queue_.rend(); ++it) {
    if (it->type == ipc::MessageType::CommitObservation) {
      return ipc::ParseCommitObservationRequest(it->payload_json);
    }
  }
  return std::nullopt;
}

std::optional<ipc::CommitObservationRequest>
TextService::first_queued_commit_observation_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  for (const auto& item : ipc_send_queue_) {
    if (item.type == ipc::MessageType::CommitObservation) {
      return ipc::ParseCommitObservationRequest(item.payload_json);
    }
  }
  return std::nullopt;
}

std::optional<ipc::ObserveTypoRequest> TextService::last_queued_typo_observation_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  for (auto it = ipc_send_queue_.rbegin(); it != ipc_send_queue_.rend(); ++it)
    if (it->type == ipc::MessageType::ObserveTypo)
      return ipc::ParseObserveTypoRequest(it->payload_json);
  return std::nullopt;
}

void TextService::set_corrected_candidates_for_test(const std::string& reading,
                                                    const std::string& corrected_reading,
                                                    std::vector<ipc::CandidateField> candidates,
                                                    std::optional<uint64_t> request_id) {
  std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
  candidates_ = BuildTipCandidates(corrected_reading.empty() ? reading : corrected_reading,
                                   std::move(candidates), false, false);
  ipc_has_request_ = false;
  corrected_reading_result_.reset();
  if (!corrected_reading.empty())
    corrected_reading_result_ =
        CorrectedReadingResult{request_id.value_or(ipc_pending_id_), reading, corrected_reading};
}

void TextService::answer_query_for_test(uint64_t query_token, const std::string& reading,
                                        std::vector<ipc::CandidateField> candidates,
                                        const std::string& corrected_reading) {
  std::scoped_lock lock(ipc_mtx_, candidates_mtx_);
  candidates_ = BuildTipCandidates(corrected_reading.empty() ? reading : corrected_reading,
                                   std::move(candidates), false, false);
  candidates_query_token_ = query_token;
  corrected_reading_result_.reset();
  if (!corrected_reading.empty())
    corrected_reading_result_ = CorrectedReadingResult{ipc_pending_id_, reading, corrected_reading};
}

std::vector<ipc::MessageType> TextService::queued_ipc_types_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  std::vector<ipc::MessageType> types;
  types.reserve(ipc_send_queue_.size());
  for (const auto& item : ipc_send_queue_) types.push_back(item.type);
  return types;
}

void TextService::set_batch_romaji_options_for_test(bool enabled, bool preview_romaji,
                                                    bool auto_punctuation, bool ai_cleanup) {
  batch_romaji_conversion_.store(enabled);
  batch_romaji_preview_romaji_.store(preview_romaji);
  batch_conversion_ai_cleanup_.store(ai_cleanup);
  batch_auto_punctuation_.store(auto_punctuation);
}

bool TextService::batch_query_in_progress_for_test() const { return batch_query_in_progress_; }

void TextService::set_cached_batch_segments_for_test(
    std::vector<ipc::BatchConversionSegment> segments) {
  std::lock_guard<std::mutex> lock(candidates_mtx_);
  cached_batch_segments_ = std::move(segments);
  cached_batch_notice_.clear();
  if (!cached_batch_segments_.empty()) {
    const auto& first = cached_batch_segments_.front();
    candidates_ = BuildTipCandidates(first.reading, first.candidates, false, false);
    candidate_window_show_pending_ = true;
  }
}

bool TextService::has_pending_ipc_query_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return ipc_has_request_;
}

bool TextService::pending_ipc_query_is_batch_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return ipc_pending_is_batch_;
}

uint64_t TextService::pending_ipc_request_id_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return ipc_pending_id_;
}

std::string TextService::pending_ipc_reading_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return ipc_pending_reading_;
}

std::string TextService::pending_ipc_raw_romaji_for_test() {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  return ipc_pending_raw_romaji_;
}

void TextService::set_ipc_pipe_name_for_test(std::string pipe_name) {
  ipc_pipe_name_for_test_ = std::move(pipe_name);
}

void TextService::start_ipc_worker_for_test() { StartIpcWorker(); }

void TextService::stop_ipc_worker_for_test() { StopIpcWorker(); }
#endif

bool TextService::BatchRomajiEnabled() const {
  return batch_romaji_conversion_.load(std::memory_order_relaxed) &&
         !IsKanaInputStyle(InputStyleForKey());
}

bool TextService::BatchRomajiTakesSymbol() const {
  if (!ShowsClosedSelection()) return BatchRomajiEnabled();
  return batch_romaji_conversion_.load(std::memory_order_relaxed) &&
         !IsKanaInputStyle(local_settings_.InputStyleSnapshot());
}

bool TextService::HasCompositionInput() const {
  return !preedit_kana_.empty() || romaji_.HasPending() || !batch_raw_romaji_.empty();
}

TipInputStyle TextService::InputStyleForKey() const {
  return HasCompositionInput() ? composition_input_style_ : local_settings_.InputStyleSnapshot();
}

TipInputStyle TextService::KanaInputStyleForKey(bool next_input) const {
  if (emoji_mode_ != EmojiMode::Inactive || UnicodeInputActive()) return TipInputStyle::Default;
  return next_input ? local_settings_.InputStyleSnapshot() : InputStyleForKey();
}

std::string TextService::MixedEnglishRawRomajiFor(const std::string& reading, bool secure) const {
  // M63 section 5: the M60 setting and capability, the M63 setting and
  // capability, inputStyle default with the built-in romaji table (the Host
  // has no other table, input-style-spec §5), a field that is not secure,
  // romaji that still spells the reading, and the section 10 length limit.
  if (secure || !EnglishCandidatesEnabled() ||
      !ipc_host_mixed_english_.load(std::memory_order_relaxed) ||
      !local_settings_.MixedEnglishAutoConversionSnapshot() || romaji_.HasCustomTable() ||
      InputStyleForKey() != TipInputStyle::Default)
    return {};
  auto raw_romaji = EnglishRawRomajiFor(reading);
  if (raw_romaji.size() > core::MixedRomajiSplitOptions{}.max_raw_length) return {};
  return raw_romaji;
}

bool TextService::EnglishCandidatesEnabled() const {
  return ipc_host_english_candidates_.load(std::memory_order_relaxed) &&
         local_settings_.InlineEnglishCandidatesSnapshot();
}

std::string TextService::EnglishRawRomajiFor(const std::string& reading) const {
  // Kana input sends no typed romaji (input-style-spec §6), also when a commit
  // undo brought back the romaji of an earlier input.
  if (english_raw_romaji_.empty() || reading.empty() || IsKanaInputStyle(InputStyleForKey()))
    return {};
  const auto& table = batch_romaji_table_;
  // The reading is either the preview (pending romaji shown as typed) or, once
  // Space flushed it, the committed conversion; the romaji must spell one.
  if (ApplyDefaultCompositionPunctuation(
          core::RomajiKanaConverter::ConvertForCommit(english_raw_romaji_, table)) == reading ||
      ApplyDefaultCompositionPunctuation(
          core::RomajiKanaConverter::Preview(english_raw_romaji_, table)) == reading)
    return english_raw_romaji_;
  return {};
}

std::string TextService::RawKeysFor(const std::string& reading) const {
  // The built-in table only, as for alt_readings: the Host reads the keys with
  // its own romaji rules.
  if (batch_romaji_table_) return {};
  auto keys = EnglishRawRomajiFor(reading);
  if (keys.size() > ipc::kMaxRawKeysBytes) return {};
  for (auto& key : keys) {
    // Shift is kept for M60; the typo correction reads keys, not case.
    const auto lower = static_cast<char>(std::tolower(static_cast<unsigned char>(key)));
    // Section 12.12.1: a digit or another symbol (、。？！ keep , . ? !) leaves
    // the alphabet, and the Host drops such keys whole, so none are sent.
    if (!((lower >= 'a' && lower <= 'z') || lower == '-' || lower == '\'')) return {};
    key = lower;
  }
  return keys;
}

std::vector<std::string> TextService::AltReadingsFor(const std::string& reading,
                                                     size_t max_ambiguous) const {
  // The built-in table only (a custom table has no "nn" rule), and only while
  // the typed romaji still spells the reading: after an edit or a corrected
  // reading the romaji may belong to another reading.
  if (batch_romaji_table_ || EnglishRawRomajiFor(reading).empty()) return {};
  auto readings = core::RomajiKanaConverter::AmbiguousReadings(english_raw_romaji_, max_ambiguous);
  if (readings.size() < 2 || ApplyDefaultCompositionPunctuation(readings.front()) != reading)
    return {};
  readings.erase(readings.begin());
  for (auto& alternative : readings) alternative = ApplyDefaultCompositionPunctuation(alternative);
  return readings;
}

std::string TextService::ObservedReading(const std::string& reading,
                                         const ipc::CandidateField& chosen) const {
  if (chosen.reading.empty() || chosen.reading == reading) return reading;
  const auto alternatives = AltReadingsFor(reading, kWindowAmbiguousPositions);
  return std::find(alternatives.begin(), alternatives.end(), chosen.reading) != alternatives.end()
             ? chosen.reading
             : reading;
}

void TextService::SyncEnglishRawRomaji() {
  const std::string surface = CurrentPreeditSurface();
  while (!english_raw_romaji_.empty() && EnglishRawRomajiFor(surface).empty())
    english_raw_romaji_.pop_back();
}

std::string TextService::BatchPreviewSurface() const {
  if (batch_romaji_preview_romaji_.load(std::memory_order_relaxed)) {
    return ApplyDefaultCompositionPunctuation(batch_raw_romaji_);
  }
  return ApplyCompositionSymbols(
      core::RomajiKanaConverter::Preview(batch_raw_romaji_, batch_romaji_table_));
}

std::string TextService::BatchReadingForConversion() const {
  return ApplyCompositionSymbols(
      core::RomajiKanaConverter::ConvertForCommit(batch_raw_romaji_, batch_romaji_table_));
}

void TextService::RefreshBatchPreeditSurface() {
  preedit_kana_ = BatchPreviewSurface();
  DropClosedSelection();
  shown_batch_segments_.clear();
  shown_batch_notice_.clear();
  batch_segment_selections_.clear();
  batch_segment_cursor_ = 0;
  std::lock_guard<std::mutex> lock(candidates_mtx_);
  cached_batch_segments_.clear();
  cached_batch_notice_.clear();
}

void TextService::ClearBatchState() {
  batch_learning_allowed_ = true;
  shown_batch_segments_.clear();
  shown_batch_notice_.clear();
  batch_segment_selections_.clear();
  batch_segment_cursor_ = 0;
  emoji_mode_ = EmojiMode::Inactive;
  batch_raw_romaji_.clear();
  // Every composition end (commit, cancel, lifecycle) passes here. Romaji
  // left over would spell a later reading again, for example the same reading
  // reconverted, and go out as raw_romaji the user did not type for it.
  english_raw_romaji_.clear();
  batch_romaji_table_.reset();
  batch_query_in_progress_ = false;
}

std::optional<std::string> TextService::PostCommitObservation(
    const std::string& reading, const ipc::CandidateField& chosen,
    const std::vector<ipc::CandidateField>& shown, bool secure, bool learning_allowed,
    std::optional<CommitExposure> exposure) {
  using namespace std::chrono;
  const uint64_t now_ms = static_cast<uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());

  ipc::CommitObservationRequest req;
  req.reading = reading;
  req.chosen = chosen;
  req.shown = shown;
  req.left_context = "";
  req.timestamp_ms = now_ms;
  req.observation_id = NextCommitObservationId();
  req.secure = secure;
  req.learning_allowed = learning_allowed;
  req.app = AppToSend(secure, learning_allowed);

  if (exposure && !req.secure && req.learning_allowed && !req.observation_id.empty() &&
      exposure->origin->generation == exposure_generation_.load(std::memory_order_relaxed) &&
      exposure->shown_at_ms != 0 && exposure->shown_at_ms <= now_ms) {
    req.exposure_id = exposure->origin->id;
    req.shown_at_ms = exposure->shown_at_ms;
    req.shown_candidate_indices = std::move(exposure->positions);
    auto payload = ipc::BuildCommitObservationRequest(req);
    if (payload.size() < ipc::kMaxFrameSize - 1024) {
      PostIpcSend(ipc::MessageType::CommitObservation, std::move(payload), true);
      return std::move(req.observation_id);
    }
    req.exposure_id.reset();
    req.shown_at_ms.reset();
    req.shown_candidate_indices.reset();
  }
  PostIpcSend(ipc::MessageType::CommitObservation, ipc::BuildCommitObservationRequest(req), true);
  return std::nullopt;
}

void TextService::PostCancel(uint64_t target_request_id) {
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  ipc_send_queue_.push_back({ipc::MessageType::Cancel, ipc::BuildCancel({target_request_id}), false,
                             target_request_id, 0, CurrentActionTraceId()});
  TrimIpcSendQueueLocked();
  ipc_cv_.notify_one();
}

void TextService::PostIpcSend(ipc::MessageType type, std::string payload, bool expects_response) {
  // M46 (spec section 5): the route-common choke point. Whatever produced this
  // message, learning and prediction traffic never leaves the TIP while the
  // context is secure. Conversion traffic is not suppressed: the user still has
  // to be able to type in a password manager's notes field.
  if ((secure_input_.load(std::memory_order_relaxed) &&
       (type == ipc::MessageType::CommitObservation ||
        type == ipc::MessageType::CommitSegmentsObservation ||
        type == ipc::MessageType::ObserveTypo || type == ipc::MessageType::QueryPredictions ||
        type == ipc::MessageType::ForgetLearningEntry ||
        type == ipc::MessageType::CommitCorrection)) ||
      (type == ipc::MessageType::QueryPredictions &&
       !prediction_allowed_.load(std::memory_order_relaxed)) ||
      (type == ipc::MessageType::ObserveTypo &&
       !typo_learning_allowed_.load(std::memory_order_relaxed)))
    return;
  std::lock_guard<std::mutex> lock(ipc_mtx_);
  ipc_send_queue_.push_back({type, std::move(payload), expects_response, 0, 0,
                             CurrentActionTraceId(),
                             typo_observation_generation_.load(std::memory_order_relaxed)});
  TrimIpcSendQueueLocked();
  ipc_cv_.notify_one();
}

// Idempotency key for one commit's learning telemetry (DEV-554). The TIP
// instance UUID scopes the counter so ids stay unique across TIP instances that
// talk to the same host. When the UUID could not be created the key is left
// empty, which tells the host to apply the observation without dedupe rather
// than to trust a key that could collide with another instance's.
std::string TextService::NextCommitObservationId() {
  if (ipc_client_id_.empty()) return {};
  const uint64_t seq = commit_observation_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
  return ipc_client_id_ + ":" + std::to_string(seq);
}

// Put the ACK-awaiting items from `items[from_index..]` back at the front of the
// send queue, oldest first, so the reconnected connection retries them instead
// of losing the commits they carry. Cancel items are not requeued: they target
// request IDs that died with the connection. Only items[from_index] is charged
// an attempt: it is the one this connection actually tried, and the rest never
// reached the pipe.
void TextService::RequeueUnackedSendItems(std::vector<IpcSendItem>& items, size_t from_index) {
  std::vector<IpcSendItem> retry;
  size_t exhausted = 0;
  for (size_t i = from_index; i < items.size(); ++i) {
    if (!items[i].expects_response) continue;
    if (i == from_index && ++items[i].attempts >= kMaxCommitObservationSendAttempts) {
      ++exhausted;
      continue;
    }
    retry.push_back(std::move(items[i]));
  }
  if (exhausted > 0) {
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_queue_item_attempts_exhausted",
               {{"dropped", static_cast<uint64_t>(exhausted)}});
  }
  if (retry.empty()) return;

  std::lock_guard<std::mutex> lock(ipc_mtx_);
  ipc_send_queue_.insert(ipc_send_queue_.begin(), std::make_move_iterator(retry.begin()),
                         std::make_move_iterator(retry.end()));
  TrimIpcSendQueueLocked();
  ipc_cv_.notify_one();
}

// Hold the send queue to its bound. Callers must hold ipc_mtx_. Every path that
// grows the queue trims it: while the host is unreachable the worker never
// re-enters ServeConnection, so trimming only on requeue would leave the queue
// unbounded during exactly the outage the bound exists for. The oldest items go
// first, because the newest commits are the ones the user is most likely to type
// again.
void TextService::TrimIpcSendQueueLocked() {
  if (ipc_send_queue_.size() <= ipc::kMaxQueuedCommitObservations) return;
  const size_t overflow = ipc_send_queue_.size() - ipc::kMaxQueuedCommitObservations;
  ipc_send_queue_.erase(ipc_send_queue_.begin(),
                        ipc_send_queue_.begin() + static_cast<std::ptrdiff_t>(overflow));
  RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "ipc_queue_backlog_trimmed",
             {{"dropped", static_cast<uint64_t>(overflow)}});
}

// --- EditSession ---

namespace {

// The text of `range` when it holds exactly `expected_length` characters.
std::optional<std::wstring> ReadRangeText(TfEditCookie ec, ITfRange* range,
                                          size_t expected_length) {
  std::wstring text(expected_length + 1, L'\0');
  ULONG length = 0;
  if (FAILED(range->GetText(ec, 0, text.data(), static_cast<ULONG>(text.size()), &length)) ||
      length != expected_length)
    return std::nullopt;
  text.resize(length);
  return text;
}

// DEV-1806 (docs/tsf-deep-integration-spec.md section 5.6): writes `text` over
// the composition, from the first character that differs from `previous`, the
// text last written there. Text the user already sees is not rewritten, and
// equal text is not written at all. The rewritten span is never empty and
// always reaches the composition end: an insertion at an anchor follows the
// anchor's gravity, while replacing text keeps it inside the composition as a
// full rewrite does. The composition is read before and after, and anything
// unexpected rewrites it whole. *range receives the composition range.
HRESULT WriteCompositionText(TfEditCookie ec, ITfComposition* composition, const std::wstring& text,
                             const std::wstring& previous, ITfRange** range) {
  *range = nullptr;
  ITfRange* whole = nullptr;
  if (FAILED(composition->GetRange(&whole)) || !whole) return E_FAIL;
  HRESULT hr = S_OK;
  size_t keep = 0;
  if (!previous.empty() && ReadRangeText(ec, whole, previous.size()) == previous) {
    if (previous == text) {
      *range = whole;
      return S_OK;
    }
    const size_t limit = std::min(previous.size(), text.size());
    while (keep < limit && previous[keep] == text[keep]) ++keep;
    if (keep == previous.size()) --keep;
    if (keep > 0 && IS_HIGH_SURROGATE(text[keep - 1])) --keep;
  }
  if (keep > 0) {
    ITfRange* tail = nullptr;
    LONG shifted = 0;
    HRESULT tail_hr = whole->Clone(&tail);
    if (SUCCEEDED(tail_hr) && !tail) tail_hr = E_UNEXPECTED;
    if (SUCCEEDED(tail_hr))
      tail_hr = tail->ShiftStart(ec, static_cast<LONG>(keep), &shifted, nullptr);
    if (SUCCEEDED(tail_hr) && shifted != static_cast<LONG>(keep)) tail_hr = E_FAIL;
    if (SUCCEEDED(tail_hr))
      tail_hr = tail->SetText(ec, 0, text.c_str() + keep, static_cast<LONG>(text.size() - keep));
    if (SUCCEEDED(tail_hr)) {
      // Take the composition's own range again rather than relying on how
      // the anchors of the copy taken before the write moved.
      whole->Release();
      whole = nullptr;
      hr = composition->GetRange(&whole);
      if (SUCCEEDED(hr) && whole && ReadRangeText(ec, whole, text.size()) == text) {
        tail->Release();
        *range = whole;
        return S_OK;
      }
      // The composition did not follow the write. Stretch it over the written
      // tail (or else empty that tail), so the full rewrite below replaces
      // the text instead of leaving a copy outside the composition.
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "preedit_partial_write_mismatch");
      if (whole) whole->Release();
      whole = nullptr;
      if (FAILED(composition->ShiftEnd(ec, tail))) (void)tail->SetText(ec, 0, L"", 0);
      tail->Release();
      if (FAILED(composition->GetRange(&whole)) || !whole) return E_FAIL;
    } else if (tail) {
      tail->Release();
    }
  }
  hr = whole->SetText(ec, 0, text.c_str(), static_cast<LONG>(text.size()));
  if (FAILED(hr)) {
    whole->Release();
    return hr;
  }
  *range = whole;
  return S_OK;
}

}  // namespace

EditSession::EditSession(TextService* service, ITfContext* context, bool deferred_commit)
    : service_(service), context_(context), deferred_commit_(deferred_commit) {
  if (deferred_commit_) service_->AddRef();
  if (context_) context_->AddRef();
}

STDMETHODIMP EditSession::QueryInterface(REFIID riid, void** ppvObj) {
  if (!ppvObj) return E_POINTER;
  *ppvObj = nullptr;
  if (riid == IID_IUnknown || riid == IID_ITfEditSession) {
    *ppvObj = static_cast<ITfEditSession*>(this);
    AddRef();
    return S_OK;
  }
  return E_NOINTERFACE;
}
STDMETHODIMP_(ULONG) EditSession::AddRef() {
  return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
}
STDMETHODIMP_(ULONG) EditSession::Release() {
  const auto c = static_cast<ULONG>(InterlockedDecrement(&ref_count_));
  if (c == 0) {
    if (context_) context_->Release();
    if (deferred_commit_) service_->Release();
    delete this;
  }
  return c;
}

STDMETHODIMP EditSession::DoEditSession(TfEditCookie ec) {
  TextService::StateAfter state_after{*service_, context_, ec};
  try {
#ifdef AZOOKEY_TSF_TESTING
    if (testing::ConsumeComBoundaryAllocationFailureForTest()) {
      throw std::bad_alloc();
    }
#endif
    if (deferred_commit_) {
      // tsf-deep-integration-spec §2.4.1: a commit the key retry, a lifecycle
      // commit or a cleanup already finished or dropped is not written again.
      ITfContext* waiting =
          service_->commit_context_ ? service_->commit_context_ : service_->active_context_;
      if (!service_->committing_ || !SameComIdentity(waiting, context_)) return S_OK;
      // Only the last held open/close key decides whether to close. Like an
      // Off click, it can commit the selected surface and remaining reading
      // together (segment-editing-spec §4).
      const auto& keys = service_->retry_waiting_keys_;
      const auto convert_keys = service_->local_settings_.ConvertKeysActionSnapshot();
      std::string_view close_source;
      for (auto key = keys.rbegin(); key != keys.rend(); ++key) {
        const uint32_t modifiers =
            ReadKeyModifiers([&](int vk) { return (key->key_state[vk] & 0x80) != 0; });
        const auto action =
            ClassifyOpenCloseKey(static_cast<uint32_t>(key->key), modifiers, convert_keys);
        if (action == OpenCloseKeyAction::None) continue;
        if (action == OpenCloseKeyAction::Close)
          close_source = key->key == VK_NONCONVERT ? "nonconvert_key" : "ime_off_key";
        if (action == OpenCloseKeyAction::Toggle && service_->keyboard_open_)
          close_source = "toggle_key";
        break;
      }
      ITfEditSession* commit = NewComBoundaryObject<EditSession>(service_, context_);
      if (!commit) return E_OUTOFMEMORY;
      if (!close_source.empty()) service_->CommitPendingSegmentAsWhole();
      const HRESULT commit_hr = commit->DoEditSession(ec);
      commit->Release();
      if (FAILED(commit_hr) || service_->committing_) return commit_hr;
      const HRESULT finish_hr = service_->FinishDeferredCommit(context_);
      if (FAILED(finish_hr) || close_source.empty()) return finish_hr;
      // The text is already committed, even if closing the compartment fails.
      try {
        if (const HRESULT close_hr = service_->SetKeyboardOpen(false, close_source);
            FAILED(close_hr)) {
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "keyboard_open_deferred_close_failed",
                     {{"hr", static_cast<int64_t>(close_hr)}});
        }
      } catch (const std::bad_alloc&) {
        LogComBoundaryException("EditSession::DeferredClose", E_OUTOFMEMORY);
      } catch (...) {
        LogComBoundaryException("EditSession::DeferredClose", E_FAIL);
      }
      return S_OK;
    }
    // DEV-1845: the OnEndEdit that follows reports this session's own caret
    // move, which must not end the mark of an edit key.
    service_->tip_edit_session_ran_ = true;
    // A queued normal-preedit callback must not rewrite the fixed bracket pair.
    if (service_->bracket_composition_) return S_OK;
    // DEV-1637: a session still queued in a context input was carried away
    // from, or passed through (DEV-2353), must neither show nor commit that
    // input there.
    const auto& carried_from = service_->carried_from_contexts_;
    if (std::find(carried_from.begin(), carried_from.end(), ComIdentity(context_)) !=
        carried_from.end())
      return S_OK;

    // Ends the composition with its text removed, so nothing is committed.
    // With `place_caret`, the caret moves to where the text was.
    const auto end_composition_without_text = [&](bool place_caret = false) -> HRESULT {
      if (!service_->composition_) return S_OK;
      ITfRange* cleared_range = nullptr;
      HRESULT clear_hr = service_->composition_->GetRange(&cleared_range);
      if (SUCCEEDED(clear_hr) && cleared_range) {
        clear_hr = cleared_range->SetText(ec, 0, L"", 0);
      }
      if (SUCCEEDED(clear_hr) && cleared_range && place_caret &&
          SUCCEEDED(cleared_range->Collapse(ec, TF_ANCHOR_START))) {
        TF_SELECTION sel{};
        sel.range = cleared_range;
        (void)context_->SetSelection(ec, 1, &sel);
      }
      const bool had_range = cleared_range != nullptr;
      if (cleared_range) cleared_range->Release();
      if (FAILED(clear_hr) || !had_range) {
        // The composition stays with text no longer known (DEV-1845).
        service_->composition_range_readback_.reset();
        return FAILED(clear_hr) ? clear_hr : E_FAIL;
      }

      ITfComposition* comp = service_->composition_;
      comp->AddRef();
      service_->etw_composition_end_in_progress_ = true;
      const HRESULT end_hr = comp->EndComposition(ec);
      service_->etw_composition_end_in_progress_ = false;
      if (SUCCEEDED(end_hr) && service_->composition_ == comp) {
        service_->composition_ = nullptr;
        service_->UnadviseCompositionMouseSink();
        comp->Release();
      }
      comp->Release();
      if (FAILED(end_hr)) {
        // The composition stays emptied; the old basis would read as an
        // app edit in OnEndEdit (DEV-1845).
        service_->composition_range_readback_.reset();
        return end_hr;
      }
      core::EtwLogger::LogCompositionEnd(service_->etw_composition_length_, false);
      // commit-undo-spec §7: a put-back input that ends uncommitted owes no "undo".
      service_->pending_undo_correction_.reset();
      return S_OK;
    };
    // DEV-1954: text a composition leaves in the document keeps no preedit
    // attribute (tsf-deep-integration-spec §5.6). A failure only leaves the
    // attribute behind; it never stops the composition from ending.
    const auto clear_display_attributes = [&](ITfRange* range) {
      if (!range) return;
      ITfProperty* property = nullptr;
      const HRESULT property_hr = context_->GetProperty(GUID_PROP_ATTRIBUTE, &property);
      if (SUCCEEDED(property_hr) && property && FAILED(ClearDisplayAttributes(ec, property, range)))
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
                   "commit_display_attribute_clear_failed");
      if (property) property->Release();
    };
    const auto clear_composition_display_attributes = [&](ITfComposition* composition) {
      ITfRange* range = nullptr;
      if (SUCCEEDED(composition->GetRange(&range))) clear_display_attributes(range);
      if (range) range->Release();
    };
    // DEV-1928: the first key moves to the focused document (OnSetFocus). The
    // caret stays where it was, so a return of the key lands there.
    if (service_->discarding_first_key_composition_)
      return end_composition_without_text(/*place_caret=*/true);
    // DEV-1845: the app changed the composition's text after the TIP last
    // wrote it. The composition ends with the app's text, before this session
    // shows any input typed since.
    if (service_->external_edit_end_pending_) {
      if (ITfComposition* comp = service_->composition_) {
        // Detached first: the input typed since belongs to the next
        // composition, so the termination callback must not clear it.
        service_->composition_ = nullptr;
        service_->UnadviseCompositionMouseSink();
        clear_composition_display_attributes(comp);
        const HRESULT end_hr = comp->EndComposition(ec);
        if (FAILED(end_hr)) {
          service_->composition_ = comp;
          service_->composition_range_readback_.reset();
          return end_hr;
        }
        comp->Release();
        core::EtwLogger::LogCompositionEnd(service_->etw_composition_length_, false);
        // Ended with the app's text, not committed (commit-undo-spec §6, §7).
        service_->pending_undo_correction_.reset();
      }
      service_->external_edit_end_pending_ = false;
    }

    const auto set_reading = [&](ITfRange* range, size_t length) noexcept {
      if (!range || service_->immersive_mode_ || service_->commit_readings_.empty() ||
          service_->secure_input_.load(std::memory_order_relaxed))
        return;
      try {
        if (!service_->EvaluatePrivacy(context_, false, ec).secure)
          ApplyReadingProperty(context_, ec, range, &service_->commit_readings_,
                               static_cast<LONG>(length));
      } catch (...) {
        ReadingWarning("privacy");
      }
    };

    // M66 (segment-editing-spec §6.2): a partial commit. The first segment
    // leaves the composition as committed text and the remaining reading stays
    // in it. Without a composition of the TIP's to shift (the host ended it),
    // the commit below writes the surface and the remaining reading whole.
    if (service_->committing_ && service_->partial_commit_) {
      if (!service_->terminated_composition_surface_.empty() || !service_->composition_) {
        service_->CommitPendingSegmentAsWhole();
      } else {
        const std::wstring surface = Utf8ToWide(service_->partial_commit_->surface);
        const std::wstring remaining = Utf8ToWide(service_->partial_commit_->remaining);
        ITfComposition* comp = service_->composition_;
        // Step 1: the composition holds the surface and the remaining reading.
        ITfRange* written = nullptr;
        HRESULT hr =
            WriteCompositionText(ec, comp, surface + remaining,
                                 Utf8ToWide(service_->composition_range_surface_), &written);
        if (FAILED(hr)) {
          // The range may hold part of the write (DEV-1845); the commit waits.
          service_->composition_range_surface_.clear();
          service_->composition_range_readback_.reset();
          return hr;
        }
        Microsoft::WRL::ComPtr<ITfRange> whole;
        whole.Attach(written);
        service_->composition_range_surface_ = service_->commit_surface_;
        // Step 2: the surface keeps no preedit attribute (tsf-deep-integration-spec
        // §5.6). Step 3: the composition starts after it.
        Microsoft::WRL::ComPtr<ITfRange> head;
        LONG shifted = 0;
        hr = whole->Clone(head.GetAddressOf());
        if (SUCCEEDED(hr) && !head) hr = E_UNEXPECTED;
        if (SUCCEEDED(hr)) hr = head->Collapse(ec, TF_ANCHOR_START);
        if (SUCCEEDED(hr))
          hr = head->ShiftEnd(ec, static_cast<LONG>(surface.size()), &shifted, nullptr);
        if (SUCCEEDED(hr) && shifted != static_cast<LONG>(surface.size())) hr = E_FAIL;
        if (SUCCEEDED(hr)) {
          clear_display_attributes(head.Get());
          set_reading(head.Get(), surface.size());
          hr = head->Collapse(ec, TF_ANCHOR_END);
        }
        if (SUCCEEDED(hr)) hr = comp->ShiftStart(ec, head.Get());
        if (SUCCEEDED(hr)) {
          service_->composition_range_surface_ = service_->partial_commit_->remaining;
        } else {
          // §6.2: the surface alone ends the composition, and the remaining
          // reading starts a new one right after it, in the update below.
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "partial_commit_shift_start_failed");
          hr = whole->SetText(ec, 0, surface.c_str(), static_cast<LONG>(surface.size()));
          if (FAILED(hr)) {
            service_->composition_range_surface_.clear();
            service_->composition_range_readback_.reset();
            return hr;
          }
          service_->composition_range_surface_ = service_->partial_commit_->surface;
          clear_display_attributes(whole.Get());
          set_reading(whole.Get(), surface.size());
          // Detached first, so a termination callback leaves the remaining
          // reading alone. The mouse sink goes only with the composition.
          service_->composition_ = nullptr;
          service_->etw_composition_end_in_progress_ = true;
          const HRESULT end_hr = comp->EndComposition(ec);
          service_->etw_composition_end_in_progress_ = false;
          if (FAILED(end_hr)) {
            service_->composition_ = comp;
            service_->composition_range_readback_.reset();
            return end_hr;
          }
          service_->UnadviseCompositionMouseSink();
          comp->Release();
          core::EtwLogger::LogCompositionEnd(surface.size(), true);
          if (SUCCEEDED(whole->Collapse(ec, TF_ANCHOR_END))) {
            TF_SELECTION sel{};
            sel.range = whole.Get();
            (void)context_->SetSelection(ec, 1, &sel);
          }
          service_->composition_range_surface_.clear();
        }
        // The update below takes the range the remaining reading's left
        // context is read from.
        if (service_->composition_range_) {
          service_->composition_range_->Release();
          service_->composition_range_ = nullptr;
        }
        service_->composition_range_readback_.reset();
        service_->committing_ = false;
        service_->commit_surface_.clear();
        service_->commit_readings_.clear();
        service_->completed_partial_commit_ = std::move(service_->partial_commit_);
        service_->partial_commit_.reset();
        // What a commit does once its text is in the document: the first
        // segment's observation (§8), and no undo target (commit-undo-spec §8).
        service_->last_learned_commit_pairs_.clear();
        service_->PostPendingCommitObservation();
        service_->last_commit_undo_pair_.reset();
        service_->pending_undo_correction_.reset();
        // The remaining reading as reading input shows it. The commit is done
        // whatever happens to this update; the next one repairs the display.
        ITfEditSession* update = NewComBoundaryObject<EditSession>(service_, context_);
        const HRESULT update_hr = update ? update->DoEditSession(ec) : E_OUTOFMEMORY;
        if (update) update->Release();
        if (FAILED(update_hr))
          RuntimeLog(azookey::logging::RuntimeLogLevel::Warn,
                     "partial_commit_preedit_update_failed");
        return S_OK;
      }
    }

    // M5/M6: commit path — set final surface text and end composition.
    if (service_->committing_) {
      // Recheck the original context on every successful callback, including
      // retries and asynchronously granted sessions after a scope change.
      if (service_->pending_typo_commit_) (void)service_->ResolvePrivacy(context_, false, ec);
      const std::string pending_commit_surface = service_->commit_surface_;
      const auto pending_commit_observation = service_->pending_commit_observation_;
      auto pending_typo_commit = std::move(service_->pending_typo_commit_);
      const std::wstring surface = Utf8ToWide(pending_commit_surface);
      bool committed_surface_in_document = true;
      // The user's own commit of a composition, not one the host ended.
      bool committed_from_composition = false;
      std::wstring terminated_text;
      std::wstring previous_surface;
      if (!service_->terminated_composition_previous_surface_.empty())
        previous_surface = Utf8ToWide(service_->terminated_composition_previous_surface_);
      if (!service_->terminated_composition_surface_.empty())
        terminated_text.resize(std::max(surface.size(), previous_surface.size()) + 1);
      service_->committing_ = false;
      service_->commit_surface_.clear();
      const auto restore_pending_commit = [&]() {
        service_->committing_ = true;
        service_->commit_surface_ = pending_commit_surface;
        service_->pending_commit_observation_ = pending_commit_observation;
        service_->pending_typo_commit_ = std::move(pending_typo_commit);
      };
      Microsoft::WRL::ComPtr<ITfRange> exposure_range;
      const auto capture_exposure_range = [&](ITfRange* range) {
        if (pending_commit_observation && pending_commit_observation->exposure &&
            SameComIdentity(context_, service_->text_edit_context_))
          (void)range->Clone(exposure_range.GetAddressOf());
      };
      const auto post_pending_commit_observation = [&]() {
        if (!pending_commit_observation) {
          service_->pending_commit_observation_.reset();
          return;
        }
        service_->pending_commit_observation_ = pending_commit_observation;
        service_->PostPendingCommitObservation(context_, ec, exposure_range.Get());
      };

      if (!service_->terminated_composition_surface_.empty()) {
        // The host ended the composition before its focus notification. Use
        // the range we last wrote, rather than the current selection, which
        // may already belong to another control. Leave text the host retained
        // untouched and restore only a range that the host emptied.
        ITfRange* range = service_->terminated_composition_range_;
        if (!range) {
          restore_pending_commit();
          return E_FAIL;
        }
        ULONG length = 0;
        const HRESULT read_hr = range->GetText(ec, 0, terminated_text.data(),
                                               static_cast<ULONG>(terminated_text.size()), &length);
        if (FAILED(read_hr)) {
          restore_pending_commit();
          return read_hr;
        }
        terminated_text.resize(length);
        // DEV-1927: an empty range may only have collapsed while the host kept
        // the text we last wrote right after it. That text is the input, not a
        // gap to fill: it is replaced, as a retained range is, never doubled.
        Microsoft::WRL::ComPtr<ITfRange> kept_range;
        if (terminated_text.empty()) {
          // Only the text after the range is replaced. The text before it is
          // read for the log alone, to show how an app collapses the range.
          enum class Beside { Match, Mismatch, Failed };
          const auto probe = [&](bool after, Microsoft::WRL::ComPtr<ITfRange>* matched) {
            Microsoft::WRL::ComPtr<ITfRange> beside;
            const LONG wanted = static_cast<LONG>(previous_surface.size());
            LONG shifted = 0;
            std::wstring text(previous_surface.size() + 1, L'\0');
            ULONG text_length = 0;
            if (FAILED(range->Clone(beside.GetAddressOf())) || !beside ||
                FAILED(after ? beside->ShiftEnd(ec, wanted, &shifted, nullptr)
                             : beside->ShiftStart(ec, -wanted, &shifted, nullptr)) ||
                shifted != (after ? wanted : -wanted) ||
                FAILED(beside->GetText(ec, 0, text.data(), static_cast<ULONG>(text.size()),
                                       &text_length)))
              return Beside::Failed;
            text.resize(text_length);
            if (text != previous_surface) return Beside::Mismatch;
            if (matched) *matched = std::move(beside);
            return Beside::Match;
          };
          std::string_view match = "no_previous";
          if (!previous_surface.empty()) {
            const Beside after = probe(/*after=*/true, &kept_range);
            match = after == Beside::Match                             ? "after"
                    : probe(/*after=*/false, nullptr) == Beside::Match ? "before_only"
                    : after == Beside::Failed                          ? "probe_failed"
                                                                       : "none";
          }
          service_->LogKeyPathTerminatedCommit(kept_range ? "replaced_kept_text"
                                               : service_->terminated_composition_after_app_edit_
                                                   ? "discarded"
                                                   : "restored",
                                               match);
        }
        // DEV-1845: right after an edit key the TIP left to the app, an empty
        // range with no kept text after it is the app's edit, not a gap.
        const bool after_app_edit = service_->terminated_composition_after_app_edit_;
        const auto log_app_edit = [&](std::string_view action) {
          if (after_app_edit)
            service_->LogKeyPathExternalEdit("passthrough_termination", terminated_text.empty(),
                                             action);
        };
        if (after_app_edit && terminated_text.empty() && !kept_range) {
          committed_surface_in_document = false;
          log_app_edit("discarded");
        } else if (terminated_text.empty() ||
                   (!previous_surface.empty() && terminated_text == previous_surface &&
                    terminated_text != surface)) {
          log_app_edit(kept_range ? "replaced_kept_text" : "replaced");
          ITfRange* target = kept_range ? kept_range.Get() : range;
          const HRESULT write_hr =
              target->SetText(ec, 0, surface.c_str(), static_cast<LONG>(surface.size()));
          if (FAILED(write_hr)) {
            restore_pending_commit();
            return write_hr;
          }
          // DEV-2356: text the app cleared is back; text it kept was replaced.
          if (terminated_text.empty() && !kept_range) service_->terminated_text_restored_ = true;
          // The replaced text is the terminated range from now on, so a later
          // pass over it (the lifecycle cleanup) finds the commit already there.
          if (kept_range) {
            service_->terminated_composition_range_->Release();
            service_->terminated_composition_range_ = kept_range.Detach();
          }
        } else if (terminated_text != surface) {
          // The application changed the text after our last preedit update.
          // Respect that edit instead of putting the old reading back.
          committed_surface_in_document = false;
          RuntimeLog(azookey::logging::RuntimeLogLevel::Info, "external_composition_text_changed");
          log_app_edit("kept_app_text");
        }
        // The termination cleared the text the host kept (DEV-2065); text
        // written back here, or kept by a host that refused that Clear, still
        // carries the attribute of the last preedit.
        clear_display_attributes(service_->terminated_composition_range_);
      } else if (service_->composition_) {
        ITfRange* committed_range = nullptr;
        if (!surface.empty()) {
          HRESULT text_hr = service_->composition_->GetRange(&committed_range);
          if (SUCCEEDED(text_hr) && committed_range) {
            text_hr =
                committed_range->SetText(ec, 0, surface.c_str(), static_cast<LONG>(surface.size()));
          }
          if (FAILED(text_hr) || !committed_range) {
            if (committed_range) committed_range->Release();
            restore_pending_commit();
            return FAILED(text_hr) ? text_hr : E_FAIL;
          }
        }
        // Without a surface the composition still leaves the shown preedit.
        clear_composition_display_attributes(service_->composition_);
        set_reading(committed_range, surface.size());
        // EndComposition finalizes the text in the document.
        ITfComposition* comp = service_->composition_;
        comp->AddRef();
        service_->etw_composition_end_in_progress_ = true;
        const HRESULT end_hr = comp->EndComposition(ec);
        service_->etw_composition_end_in_progress_ = false;
        if (SUCCEEDED(end_hr) && service_->composition_ == comp) {
          service_->composition_ = nullptr;
          service_->UnadviseCompositionMouseSink();
          comp->Release();
        }
        comp->Release();
        if (FAILED(end_hr)) {
          if (committed_range) committed_range->Release();
          restore_pending_commit();
          return end_hr;
        }
        core::EtwLogger::LogCompositionEnd(surface.size(), true);
        committed_from_composition = true;
        if (committed_range) {
          capture_exposure_range(committed_range);
          TF_SELECTION sel{};
          sel.range = committed_range;
          if (SUCCEEDED(committed_range->Collapse(ec, TF_ANCHOR_END))) {
            context_->SetSelection(ec, 1, &sel);
          }
          committed_range->Release();
        }
      } else if (!surface.empty()) {
        // No active composition (e.g. commit triggered before the async preedit
        // session ran); insert the surface text directly at the cursor.
        TF_SELECTION sel{};
        ULONG fetched = 0;
        HRESULT text_hr = E_FAIL;
        if (SUCCEEDED(context_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) &&
            fetched > 0 && sel.range) {
          text_hr = sel.range->SetText(ec, 0, surface.c_str(), static_cast<LONG>(surface.size()));
          if (SUCCEEDED(text_hr)) {
            capture_exposure_range(sel.range);
            if (SUCCEEDED(sel.range->Collapse(ec, TF_ANCHOR_END)))
              context_->SetSelection(ec, 1, &sel);
          }
          sel.range->Release();
        }
        if (FAILED(text_hr)) {
          restore_pending_commit();
          return text_hr;
        }
      }
      service_->commit_readings_.clear();
      service_->CompleteTypoCommit(std::move(pending_typo_commit), committed_surface_in_document);
      // This commit is now the most recent one (legacy-parity-spec §7.2); only
      // a learning observation posted below makes it forgettable.
      service_->last_learned_commit_pairs_.clear();
      service_->last_commit_undo_pair_.reset();
      service_->last_commit_exposure_id_.reset();
      service_->reconversion_exposure_target_.reset();
      // commit-undo-spec §4.2 item 5: the OnEndEdit of this session is the
      // commit's own selection change.
      service_->commit_end_edit_pending_ = true;
      if (committed_surface_in_document)
        post_pending_commit_observation();
      else
        service_->pending_commit_observation_.reset();
      service_->SendPendingUndoCorrection(
          context_, committed_from_composition && committed_surface_in_document, ec);
      return S_OK;
    }

    // Normal preedit update.
    std::string displayed_surface = service_->CurrentDisplayedPreeditSurface();
    std::string displayed_reading = service_->DrawnReading();
    const std::wstring kana = Utf8ToWide(displayed_surface);
    const std::vector<DisplayedSegment> displayed_segments = service_->DisplayedBatchSegments();

    if (kana.empty()) return end_composition_without_text();

    // Create composition if not active.
    if (!service_->composition_) {
      ITfContextComposition* pCtxComp = nullptr;
      if (FAILED(context_->QueryInterface(IID_ITfContextComposition,
                                          reinterpret_cast<void**>(&pCtxComp))) ||
          !pCtxComp)
        return E_FAIL;

      TF_SELECTION sel{};
      ULONG fetched = 0;
      context_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched);
      if (fetched == 0) {
        pCtxComp->Release();
        return E_FAIL;
      }

      sel.range->Collapse(ec, TF_ANCHOR_END);
      HRESULT hr = pCtxComp->StartComposition(ec, sel.range, service_, &service_->composition_);
      sel.range->Release();
      pCtxComp->Release();
      if (FAILED(hr) || !service_->composition_) return hr;
      ++service_->composition_generation_;
      core::EtwLogger::LogCompositionStart(kana.size());
      service_->etw_composition_length_ = kana.size();
      // prediction_state is logged once per reason for each input, so the log
      // shows why this composition's prediction window did or did not appear
      // (DEV-1747).
      service_->prediction_logged_reasons_.store(0, std::memory_order_relaxed);
    }

    // Update composition text.
    ITfRange* pRange = nullptr;
    const HRESULT set_text_hr =
        WriteCompositionText(ec, service_->composition_, kana,
                             Utf8ToWide(service_->composition_range_surface_), &pRange);
    if (FAILED(set_text_hr)) {
      // The range may hold part of the write; its text is no longer known, so
      // OnEndEdit does not take it for the app's edit (DEV-1845).
      service_->composition_range_surface_.clear();
      service_->composition_range_readback_.reset();
      return set_text_hr;
    }
    ITfRange* saved_range = nullptr;
    if (FAILED(pRange->Clone(&saved_range)) || !saved_range) {
      if (saved_range) saved_range->Release();
      pRange->AddRef();
      saved_range = pRange;
    }
    if (service_->composition_range_) service_->composition_range_->Release();
    service_->composition_range_ = saved_range;
    service_->composition_range_surface_ = std::move(displayed_surface);
    service_->composition_range_reading_ = std::move(displayed_reading);
    // DEV-1845: what the document kept of this write is what OnEndEdit checks.
    {
      service_->composition_range_readback_.reset();
      ITfRange* written = nullptr;
      if (SUCCEEDED(service_->composition_->GetRange(&written)) && written) {
        // Room for a document that lengthens the write; a full buffer may
        // hold only part of the text, so it is no basis.
        std::wstring kept(kana.size() * 2 + 16, L' ');
        ULONG kept_length = 0;
        if (SUCCEEDED(written->GetText(ec, 0, kept.data(), static_cast<ULONG>(kept.size()),
                                       &kept_length)) &&
            kept_length < kept.size()) {
          kept.resize(kept_length);
          service_->composition_range_readback_ = std::move(kept);
        }
      }
      if (written) written->Release();
    }
    service_->etw_composition_length_ = kana.size();

    // Cache the caret screen position for the candidate window anchor (M5/M19).
    {
      const RECT* text_ext_rect = nullptr;
      HWND text_extent_window = nullptr;
      RECT rc{};
      ITfContextView* pView = nullptr;
      if (SUCCEEDED(context_->GetActiveView(&pView)) && pView) {
        BOOL clipped = FALSE;
        if (pView->GetTextExt(ec, pRange, &rc, &clipped) == S_OK) {
          text_ext_rect = &rc;
          HWND view_window = nullptr;
          if (SUCCEEDED(pView->GetWnd(&view_window))) {
            text_extent_window = view_window;
          }
        }
      }
      if (pView) pView->Release();
      const CaretAnchor anchor = ResolveCurrentCaretAnchor(text_ext_rect, text_extent_window);
      service_->caret_pt_ = anchor.point;
      service_->caret_pt_valid_ = anchor.valid;
      service_->caret_rect_valid_ =
          text_ext_rect &&
          azookey::tsf::ResolveCaretRect(CurrentCaretWin32Api(), *text_ext_rect, text_extent_window,
                                         &service_->caret_rect_);
    }

    // Apply per-segment display attributes, or the input underline over the
    // whole composition (tsf-deep-integration-spec §5.6).
    std::vector<SegmentAttributeRange> ranges =
        BuildSegmentAttributeRanges(displayed_segments, service_->batch_segment_cursor_);
    LONG segments_length = 0;
    for (const auto& range : ranges) segments_length += range.length;
    if (segments_length != static_cast<LONG>(kana.size())) ranges.clear();
    service_->attributed_segments_ =
        ranges.empty() ? std::vector<DisplayedSegment>{} : displayed_segments;
    // The candidate selected without batch conversion is no segment, so clicks
    // stay with the application (§5.3). Neither is a resized first segment,
    // shown Focused before the remaining reading, Converted (§5.4,
    // segment-editing-spec §7); text that does not end with that reading
    // takes the input underline.
    if (ranges.empty() && service_->ShowsSelectedCoreCandidate()) {
      const core::InputState& state = service_->input_state_;
      if (!state.resizing_segment()) {
        ranges.push_back({0, static_cast<LONG>(kana.size()), DisplayAttributeKind::FocusedSegment});
      } else if (const std::wstring remaining = Utf8ToWide(state.RemainingReading());
                 remaining.size() < kana.size() && kana.ends_with(remaining)) {
        ranges = BuildFirstSegmentAttributeRanges(static_cast<LONG>(kana.size() - remaining.size()),
                                                  static_cast<LONG>(remaining.size()));
      }
    }
    ITfProperty* pProp = nullptr;
    if (SUCCEEDED(context_->GetProperty(GUID_PROP_ATTRIBUTE, &pProp)) && pProp) {
      service_->EnsureDisplayAttributeAtoms();
      const HRESULT attr_hr =
          ApplyDisplayAttributes(ec, pProp, pRange, ranges, service_->display_attribute_atoms_);
      if (FAILED(attr_hr)) {
        RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "preedit_display_attribute_set_failed");
      }
      pProp->Release();
    }
    // Re-advise on every update: the text of the composition changes, and a
    // tracked range is not guaranteed to grow with text inserted at its end
    // (it depends on the range's gravity), so a sink advised once at
    // StartComposition could miss clicks on later characters.
    if (!service_->mouse_event_in_progress_) service_->AdviseCompositionMouseSink(context_, pRange);

    // Keep the document caret at the end of the preedit without collapsing the
    // range used for the full-composition display attribute above.
    ITfRange* selection_range = nullptr;
    HRESULT selection_hr = pRange->Clone(&selection_range);
    if (SUCCEEDED(selection_hr) && !selection_range) selection_hr = E_UNEXPECTED;
    if (SUCCEEDED(selection_hr)) {
      selection_hr = selection_range->Collapse(ec, TF_ANCHOR_END);
      if (SUCCEEDED(selection_hr)) {
        TF_SELECTION selection{};
        selection.range = selection_range;
        selection.style.ase = TF_AE_NONE;
        selection.style.fInterimChar = FALSE;
        selection_hr = context_->SetSelection(ec, 1, &selection);
      }
      selection_range->Release();
    }
    if (FAILED(selection_hr)) {
      RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "preedit_selection_update_failed");
    }

    pRange->Release();
    return S_OK;
  } catch (const std::bad_alloc&) {
    LogComBoundaryException("EditSession::DoEditSession", E_OUTOFMEMORY);
    return E_OUTOFMEMORY;
  } catch (...) {
    LogComBoundaryException("EditSession::DoEditSession", E_FAIL);
    return E_FAIL;
  }
}

// --- Commit undo (M69, docs/commit-undo-spec.md) ---

namespace {

// The longest surface a commit undo reads back, as the NonConvert cycle.
constexpr size_t kMaxCommitUndoSurface = 4096;

// A synchronous session that runs its body once with the granted cookie.
class CommitUndoEditSession final : public ITfEditSession {
 public:
  explicit CommitUndoEditSession(std::function<HRESULT(TfEditCookie)> body)
      : body_(std::move(body)) {}

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_ITfEditSession) return E_NOINTERFACE;
    *out = static_cast<ITfEditSession*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = static_cast<ULONG>(InterlockedDecrement(&refs_));
    if (!refs) delete this;
    return refs;
  }
  STDMETHODIMP DoEditSession(TfEditCookie cookie) override {
    if (!body_ || ran_) return E_UNEXPECTED;
    ran_ = true;
    try {
      return body_(cookie);
    } catch (const std::bad_alloc&) {
      LogComBoundaryException("CommitUndoEditSession::DoEditSession", E_OUTOFMEMORY);
      return E_OUTOFMEMORY;
    } catch (...) {
      LogComBoundaryException("CommitUndoEditSession::DoEditSession", E_FAIL);
      return E_FAIL;
    }
  }
  // A provider that keeps a synchronous session must never reach the caller's
  // stack through it later.
  void Disarm() { body_ = {}; }
  bool ran() const { return ran_; }

 private:
  ~CommitUndoEditSession() = default;

  LONG refs_{1};
  std::function<HRESULT(TfEditCookie)> body_;
  bool ran_{false};
};

// The body's result, or E_FAIL when TSF did not run it (a lock not granted).
HRESULT RunCommitUndoSession(ITfContext* context, TfClientId client_id, DWORD access,
                             std::function<HRESULT(TfEditCookie)> body, bool& ran) {
  ran = false;
  auto* session = new (std::nothrow) CommitUndoEditSession(std::move(body));
  if (!session) return E_OUTOFMEMORY;
  HRESULT session_hr = E_FAIL;
  const HRESULT hr =
      context->RequestEditSession(client_id, session, TF_ES_SYNC | access, &session_hr);
  session->Disarm();
  ran = session->ran();
  session->Release();
  if (FAILED(hr)) return hr;
  return ran ? session_hr : E_FAIL;
}

// S_OK with `committed` over the `surface` right before an empty selection,
// at `expected_caret` when one is given (commit-undo-spec §4.1, §4.2 item 6).
HRESULT FindCommitBeforeCaret(ITfContext* context, TfEditCookie ec, ITfRange* expected_caret,
                              const std::wstring& surface, Microsoft::WRL::ComPtr<ITfRange>& caret,
                              Microsoft::WRL::ComPtr<ITfRange>& committed) {
  TF_SELECTION selection{};
  ULONG fetched = 0;
  const HRESULT hr = context->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &selection, &fetched);
  caret.Attach(selection.range);
  if (FAILED(hr) || fetched != 1 || !caret) return S_FALSE;
  BOOL empty = FALSE;
  if (FAILED(caret->IsEmpty(ec, &empty)) || !empty) return S_FALSE;
  if (expected_caret) {
    BOOL same = FALSE;
    if (FAILED(caret->IsEqualStart(ec, expected_caret, TF_ANCHOR_START, &same)) || !same)
      return S_FALSE;
  }
  if (FAILED(caret->Clone(committed.ReleaseAndGetAddressOf())) || !committed) return S_FALSE;
  const LONG length = static_cast<LONG>(surface.size());
  LONG shifted = 0;
  if (FAILED(committed->ShiftStart(ec, -length, &shifted, nullptr)) || shifted != -length)
    return S_FALSE;
  return ReadRangeText(ec, committed.Get(), surface.size()) == surface ? S_OK : S_FALSE;
}

}  // namespace

std::optional<std::string> TextService::FindReconversionExposureId(ITfContext* context,
                                                                   ITfRange* range,
                                                                   std::string_view surface) {
  if (!range || !reconversion_exposure_target_ ||
      surface != reconversion_exposure_target_->surface ||
      !SameComIdentity(context, text_edit_context_))
    return std::nullopt;
  const Microsoft::WRL::ComPtr<ITfRange> selection(range);
  const auto original_range = reconversion_exposure_target_->range;
  bool ran = false;
  const HRESULT hr = RunCommitUndoSession(
      context, client_id_, TF_ES_READ,
      [&](TfEditCookie cookie) {
        BOOL start_matches = FALSE;
        BOOL end_matches = FALSE;
        const bool matches = SUCCEEDED(selection->IsEqualStart(cookie, original_range.Get(),
                                                               TF_ANCHOR_START, &start_matches)) &&
                             start_matches &&
                             SUCCEEDED(selection->IsEqualEnd(cookie, original_range.Get(),
                                                             TF_ANCHOR_END, &end_matches)) &&
                             end_matches;
        return matches ? S_OK : S_FALSE;
      },
      ran);
  if (hr != S_OK || !reconversion_exposure_target_ ||
      reconversion_exposure_target_->range.Get() != original_range.Get())
    return std::nullopt;
  return reconversion_exposure_target_->observation_id;
}

void TextService::RecordCommitUndoTarget(ITfContext* context, std::string reading,
                                         const std::string& surface, std::string raw_romaji) {
  commit_undo_target_.reset();
  auto observed = std::exchange(last_commit_undo_pair_, std::nullopt);
  auto exposure_id = std::exchange(last_commit_exposure_id_, std::nullopt);
  // §4.2 item 5: only the context the text edit sink watches reports a caret
  // move after the commit. A commit that left input behind is no target.
  // DEV-2351: a commit that reaches here and records nothing logs why, by name
  // only. A refused commit retried later does not reach here (debugging.md).
  const std::string_view skipped =
      !context                                                                       ? "no_context"
      : reading.empty() || surface.empty()                                           ? "empty"
      : committing_                                                                  ? "committing"
      : composition_                                                                 ? "composition"
      : !preedit_kana_.empty() || romaji_.HasPending() || !batch_raw_romaji_.empty() ? "input_left"
      : !SameComIdentity(context, text_edit_context_) ? "not_text_edit_context"
                                                      : std::string_view{};
  if (!skipped.empty()) {
    LogKeyPathCommitUndo("not_recorded", skipped);
    return;
  }
  try {
    CommitUndoTarget target;
    target.surface = Utf8ToWide(surface);
    if (target.surface.empty() || target.surface.size() > kMaxCommitUndoSurface) {
      LogKeyPathCommitUndo("not_recorded", "surface_unusable");
      return;
    }
    Microsoft::WRL::ComPtr<ITfRange> committed;
    bool ran = false;
    const HRESULT hr = RunCommitUndoSession(
        context, client_id_, TF_ES_READ,
        [&](TfEditCookie ec) {
          return FindCommitBeforeCaret(context, ec, nullptr, target.surface, target.caret,
                                       committed);
        },
        ran);
    if (hr != S_OK) {
      LogKeyPathCommitUndo("not_recorded", ran ? "caret_not_after_commit" : "read_session_not_run");
      return;
    }
    target.context = context;
    target.reading = std::move(reading);
    target.raw_romaji = std::move(raw_romaji);
    target.observed = std::move(observed);
    if (target.observed) target.exposure_observation_id = std::move(exposure_id);
    commit_undo_target_ = std::move(target);
  } catch (...) {
    // Without a target, Ctrl+Backspace stays the app's.
    LogKeyPathCommitUndo("not_recorded", "failed");
  }
}

void TextService::TrackCommitUndoKey(WPARAM key, LPARAM key_data) {
  if (IsModifierOnlyKey(key)) return;
  const bool undo_key = key == VK_BACK && CurrentKeyModifiers() == core::kModifierCtrl;
  if (!undo_key || (key_data & kKeyWasDown) == 0) undo_key_repeat_guard_ = false;
  // Ctrl+Backspace is decided by ClaimsCommitUndoKey; any other key comes
  // after the commit first, so the commit is no longer undone (§4.2 item 1).
  if (!undo_key) DropCommitUndoTarget("other_key");
}

bool TextService::ConsumesUndoKeyRepeat(ITfContext* context, WPARAM key, LPARAM key_data) const {
  return undo_key_repeat_guard_ && key == VK_BACK && (key_data & kKeyWasDown) != 0 &&
         CurrentKeyModifiers() == core::kModifierCtrl && SameComIdentity(context, active_context_);
}

bool TextService::ClaimsCommitUndoKey(ITfContext* context) {
  AZOOKEY_ASSERT_UI_THREAD();
  if (!commit_undo_target_) return false;
  // §4.2 items 2-4. Item 6 is read in the edit session itself. DEV-2351: the
  // first item that fails names the drop.
  const std::string_view unusable =
      !context || !SameComIdentity(context, commit_undo_target_->context.Get()) ? "other_context"
      : !keyboard_open_ || alnum_mode_ || azookey::tsf::IsContextKeyboardDisabled(context)
          ? "keyboard_off"
      : composition_ || committing_ || !preedit_kana_.empty() || romaji_.HasPending() ||
              !batch_raw_romaji_.empty()
          ? "input_active"
      : candidate_ui_.IsShowing() || candidate_ui_.IsShowingPredictions() ||
              AwaitingCandidateWindow()
          ? "candidate_window"
      : emoji_mode_ != EmojiMode::Inactive || bracket_composition_ || reconversion_list_ ||
              UnicodeInputActive()
          ? "other_mode"
      : !terminated_composition_surface_.empty() ? "terminated_composition"
      : final_punctuation_hold_ || external_edit_end_pending_ || discarding_first_key_composition_
          ? "pending_state"
          : std::string_view{};
  if (!unusable.empty()) DropCommitUndoTarget(unusable);
  return unusable.empty();
}

HRESULT TextService::UndoLastCommit(ITfContext* context, uint32_t modifiers, BOOL* eaten) {
  AZOOKEY_ASSERT_UI_THREAD();
  *eaten = FALSE;
  if (!context || !commit_undo_target_) return S_OK;
  CommitUndoTarget target = std::move(*commit_undo_target_);
  commit_undo_target_.reset();
  // §7: the undo itself sends nothing. The forget pair, the Backspace undo
  // window and the NonConvert cycle named the commit that now leaves.
  last_learned_commit_pairs_.clear();
  undo_target_.reset();
  recent_character_form_commit_.reset();
  character_form_cycle_state_.reset();
  pending_undo_correction_.reset();

  // §5: the reading as a typed reading shows it; the session below writes it.
  auto table = local_settings_.RomajiSnapshot();
  romaji_ = {};
  romaji_.SetCustomTable(table);
  batch_romaji_table_ = std::move(table);
  preedit_kana_ = target.reading;
  english_raw_romaji_ = target.raw_romaji;
  core_marked_surface_ = target.reading;
  core_input_active_ = true;
  input_state_ = input_state_.Reset();
  live_display_reading_.clear();
  live_display_surface_.clear();
  live_display_segments_.clear();
  live_display_auto_punctuation_ = false;
  live_carries_.clear();
  composition_range_surface_.clear();
  composition_range_readback_.reset();
  std::erase(carried_from_contexts_, ComIdentity(context));
  if (active_context_ != context) {
    if (active_context_) active_context_->Release();
    active_context_ = context;
    active_context_->AddRef();
  }

  enum class Stage { Unverified, NotStarted, NotWritten, Restored };
  Stage stage = Stage::Unverified;
  bool ran = false;
  const HRESULT session_hr = RunCommitUndoSession(
      context, client_id_, TF_ES_READWRITE,
      [&](TfEditCookie ec) -> HRESULT {
        // §6 step 1: the commit is still right before the caret.
        Microsoft::WRL::ComPtr<ITfRange> caret;
        Microsoft::WRL::ComPtr<ITfRange> committed;
        HRESULT hr = FindCommitBeforeCaret(context, ec, target.caret.Get(), target.surface, caret,
                                           committed);
        if (hr != S_OK) return hr;
        // Step 2: the composition over the committed surface.
        stage = Stage::NotStarted;
        Microsoft::WRL::ComPtr<ITfContextComposition> composer;
        hr = context->QueryInterface(IID_PPV_ARGS(&composer));
        if (FAILED(hr) || !composer) return FAILED(hr) ? hr : E_NOINTERFACE;
        ITfComposition* started = nullptr;
        hr = composer->StartComposition(ec, committed.Get(), this, &started);
        if (FAILED(hr) || !started) {
          if (started) started->Release();
          return FAILED(hr) ? hr : E_FAIL;
        }
        composition_ = started;
        ++composition_generation_;
        const size_t reading_length = Utf8ToWide(target.reading).size();
        core::EtwLogger::LogCompositionStart(reading_length);
        etw_composition_length_ = reading_length;
        prediction_logged_reasons_.store(0, std::memory_order_relaxed);
        // Steps 3-4: the reading, its input attribute and the caret at its
        // end, written as every preedit update writes them.
        if (!immersive_mode_ && !secure_input_.load(std::memory_order_relaxed)) {
          try {
            if (!EvaluatePrivacy(context, false, ec).secure)
              ApplyReadingProperty(context, ec, committed.Get(), nullptr, 0);
          } catch (...) {
            ReadingWarning("privacy");
          }
        }
        stage = Stage::NotWritten;
        ITfEditSession* write = NewComBoundaryObject<EditSession>(this, context);
        hr = write ? write->DoEditSession(ec) : E_OUTOFMEMORY;
        if (write) write->Release();
        if (SUCCEEDED(hr) && composition_ && composition_range_surface_ == target.reading) {
          stage = Stage::Restored;
          return S_OK;
        }
        // §6: the composition ends with the committed surface; the document
        // keeps its text.
        if (ITfComposition* comp = composition_) {
          ITfRange* range = nullptr;
          if (SUCCEEDED(comp->GetRange(&range)) && range) {
            (void)range->SetText(ec, 0, target.surface.c_str(),
                                 static_cast<LONG>(target.surface.size()));
            Microsoft::WRL::ComPtr<ITfProperty> property;
            if (SUCCEEDED(context->GetProperty(GUID_PROP_ATTRIBUTE, property.GetAddressOf())) &&
                property)
              (void)ClearDisplayAttributes(ec, property.Get(), range);
            range->Release();
          }
          comp->AddRef();
          etw_composition_end_in_progress_ = true;
          const HRESULT end_hr = comp->EndComposition(ec);
          etw_composition_end_in_progress_ = false;
          if (SUCCEEDED(end_hr) && composition_ == comp) {
            composition_ = nullptr;
            UnadviseCompositionMouseSink();
            comp->Release();
          }
          comp->Release();
          core::EtwLogger::LogCompositionEnd(target.surface.size(), true);
        }
        if (composition_range_) {
          composition_range_->Release();
          composition_range_ = nullptr;
        }
        composition_range_surface_.clear();
        composition_range_readback_.reset();
        return FAILED(hr) ? hr : E_FAIL;
      },
      ran);

  if (stage != Stage::Restored) {
    preedit_kana_.clear();
    romaji_.Reset();
    core_marked_surface_.clear();
    english_raw_romaji_.clear();
    input_state_ = input_state_.Reset();
    // Only the name of the reason (§6); never the reading or the surface.
    const char* reason = !ran                         ? "edit_session_refused"
                         : stage == Stage::Unverified ? "commit_not_found"
                         : stage == Stage::NotStarted ? "composition_not_started"
                                                      : "reading_not_written";
    RuntimeLog(azookey::logging::RuntimeLogLevel::Warn, "commit_undo_failed",
               {{"reason", SafeLogText(reason)}});
    // §6: once the composition was started the key is the TIP's; before
    // that the document is unchanged and the app takes the key.
    if (stage == Stage::NotWritten) {
      *eaten = TRUE;
      undo_key_repeat_guard_ = true;
    }
    return session_hr == E_OUTOFMEMORY ? session_hr : S_OK;
  }

  // §5: core enters Composing (Previewing with live conversion) after the
  // session and asks for the reading's candidates once.
  *eaten = TRUE;
  undo_key_repeat_guard_ = true;
  // The romaji table goes in as for a typed input; the state stays Idle.
  input_state_ = input_state_.WithComposition(std::string{}, romaji_)
                     .WithLiveConversion(local_settings_.LiveConversionSnapshot())
                     .WithPunctuationConversion(local_settings_.PunctuationConversionSnapshot());
  core::UserActionEvent event{core::UserAction::UndoCommit, 0, modifiers, 0};
  event.reading = target.reading;
  const HRESULT apply_hr = ApplyInputStateResult(context, input_state_.HandleEvent(event));
  if (target.observed)
    pending_undo_correction_ =
        PendingUndoCorrection{std::move(target.observed->first), std::move(target.observed->second),
                              composition_generation_, std::move(target.exposure_observation_id)};
  return apply_hr;
}

void TextService::SendPendingUndoCorrection(ITfContext* context, bool committed_from_composition,
                                            TfEditCookie edit_cookie) {
  auto pending = std::exchange(pending_undo_correction_, std::nullopt);
  // §7: only the first commit of the composition the undo put back.
  if (!pending || !committed_from_composition ||
      pending->composition_generation != composition_generation_)
    return;
  const auto same_reading =
      std::find_if(last_learned_commit_pairs_.begin(), last_learned_commit_pairs_.end(),
                   [&](const auto& pair) { return pair.first == pending->reading; });
  if (same_reading == last_learned_commit_pairs_.end() || same_reading->second == pending->surface)
    return;
  PostCommitCorrection(context, ipc::kCorrectionKindUndo, std::move(pending->reading),
                       std::move(pending->surface), std::nullopt, edit_cookie,
                       std::move(pending->exposure_observation_id));
}

}  // namespace azookey::tsf

#undef AZOOKEY_ASSERT_UI_THREAD
#undef AZOOKEY_BIND_IPC_THREAD
#undef AZOOKEY_ASSERT_IPC_THREAD
