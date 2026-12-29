#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/core/AiPrivacy.h"
#include "azookey/core/AppProfileResolver.h"
#include "azookey/core/PrivacyPolicy.h"
#include "azookey/core/SecureApps.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/ipc/Payloads.h"

namespace azookey::host {

enum class SettingsLoadStatus {
  Loaded,
  Missing,
  Invalid,
};

struct RuntimeModelSettings {
  bool enabled{true};
  std::string selected_path;
  std::string backend_preference{"auto"};
  std::string ep_preference{"auto"};
  int32_t n_gpu_layers{-1};
  bool auto_load_on_host_start{true};
  bool fallback_to_simple_converter{true};
  bool benchmark_on_model_change{false};
};

// M32 autoUpdate.*; docs/sideload-packaging-spec.md section 6. Opt-in.
struct RuntimeAutoUpdateSettings {
  bool enabled{false};
  std::string channel{"stable"};
  int32_t check_interval_hours{24};
};

// M36 autoWordRegistration.*; docs/auto-word-registration-spec.md section 8.
// trending_enabled and trending_interval_hours are parsed here so the settings
// round-trip is complete, but nothing consumes them until M36-B lands.
struct RuntimeAutoWordSettings {
  bool mining_enabled{true};
  bool trending_enabled{false};
  std::string registration_mode{"confirm"};
  int32_t mining_min_count{3};
  int32_t trending_interval_hours{24};
};

// M55 typoCorrection.*; docs/typo-correction-learning-spec.md section 12.14.
// `mode` is the v2 mode after the section 12.14 migration from the v1 root
// typoCorrectionMode. The engine reads `enabled`, `mode`,
// `max_reading_hypotheses` and the two confidences through
// ApplyRuntimeSettingsToEngineConfig, and the ObserveTypo gate reads `enabled`
// and `mode` with `learn_personal_patterns` (PrivacyGuard::typo_learning).
// `keyboard_layout` holds only auto, the layout the engine uses.
struct RuntimeTypoCorrectionSettings {
  bool enabled{true};
  std::string mode{"suggest"};
  bool learn_personal_patterns{true};
  std::string keyboard_layout{"auto"};
  int32_t max_reading_hypotheses{3};
  double min_confidence_for_ranking{0.70};
  double min_confidence_for_top_candidate{0.90};
  // typoCorrection.recordAppName: whether a recorded typo event keeps the app
  // name (section 12.12) and the app of a request orders the corrections
  // (section 12.9). The engine reads it through
  // ApplyRuntimeSettingsToEngineConfig.
  bool record_app_name{false};
  // Fixed to true for the M55 apply gate (sections 12.11 and 12.12.2). The
  // Host does not consult it: a secure request and privacy_mode_secure stop the
  // correction whatever it holds (section 12.12.2).
  bool disable_in_secret_apps{true};
};

// M47 safeMode.*; docs/dev-infrastructure-spec.md section 8.5.3. Only the
// Host writes it (on a crash loop) and only the user clears it.
struct RuntimeSafeModeSettings {
  bool enabled{false};
  std::string entered_at;
  int32_t last_crash_count{0};
};

struct RuntimeSettings {
  std::shared_ptr<const core::AppProfileResolver> app_profiles;
  const core::AppProfileResolver& AppProfiles() const {
    static const auto defaults = core::AppProfileResolver::FromSettings(ipc::json::Value{});
    return app_profiles ? *app_profiles : defaults;
  }
  NllConfig nll;
  reranker::TinyRerankerConfig tiny_reranker;
  bool exposure_trace_enabled{};
  DictionaryLayerConfig dictionary;
  std::string input_mode{"hiragana"};
  bool live_conversion{false};
  bool dynamic_punctuation{false};
  std::string dynamic_punctuation_style{"ja"};
  std::string dynamic_punctuation_stability{"onPause"};
  int32_t dynamic_punctuation_idle_ms{400};
  double segment_boundary_confidence{0.5};
  std::string punctuation_rules_path{"%LOCALAPPDATA%\\azooKey\\punctuation-rules.tsv"};
  bool llm_magic_conversion{false};
  std::string log_level{"info"};
  std::string crash_report_consent{"off"};
  // M46 privacy.secureApps / autoSecureInput / showSecureIndicator, parsed so the host holds
  // the same values the TIP does. Matching against core::kDefaultSecureApps is
  // the TIP's job: the host does not resolve the foreground app (spec 5.1.1),
  // and the indicator is drawn by the TIP's candidate window.
  std::vector<std::string> secure_apps;
  bool auto_secure_input{true};
  bool show_secure_indicator{true};
  std::string input_style{"default"};
  std::string custom_romaji_table_path{"%LOCALAPPDATA%\\azooKey\\custom-romaji.tsv"};
  bool prediction_enabled{true};
  std::string ai_backend{"none"};
  core::AiPrivacy ai_privacy{true, false};  // No settings file: no external AI consent.
  // Unlike AI external access, offline mode also forbids public asset downloads.
  bool offline_mode{false};
  core::PrivacyPolicy privacy_policy{false, false, true};
  // The user's privacy setting resolves to secure (mode secure, or an unreadable,
  // invalid or unknown setting), before SafeMode forces privacy_policy secure to
  // stop learning. SafeMode keeps predictions (section 8.5.3); this does not.
  bool privacy_mode_secure{false};
  int32_t open_ai_timeout_ms{30000};
  std::string open_ai_api_key;
  std::string open_ai_api_endpoint{"https://api.openai.com/v1"};
  std::string open_ai_model{"gpt-4o-mini"};
  bool include_context_in_ai_transform{true};
  bool context_reselection{false};
  bool post_commit_lint{false};
  bool retroactive_recompute{false};
  bool sentence_completion{false};
  std::string backend_preference{"auto"};
  std::string ep_preference{"auto"};
  RuntimeModelSettings model;
  // Both root backendPreference and model.backendPreference are present; the
  // model value is used and the Host logs a warning (M45 section 5.2).
  bool backend_preference_conflict{false};
  std::string power_profile{"auto"};
  int32_t inference_threads{0};
  int32_t max_candidates{9};
  int32_t max_context_length{30};
  bool batch_romaji_conversion{false};
  std::string batch_romaji_preview_style{"kana"};
  std::string batch_conversion_mode{"neural"};
  bool batch_auto_punctuation{false};
  // M60 (docs/inline-english-candidate-spec.md section 7). The TIP sends
  // inlineEnglishCandidates per request; the Host keeps it for diagnostics.
  bool inline_english_candidates{false};
  EnglishCandidateConfig english{true, false, 2, 0.6, false, kDefaultEnglishDictionaryPath};
  bool number_rewriter{false};
  bool katakana_rewriter{false};
  // M62-E (docs/candidate-rewriter-spec.md §20.10).
  bool date_time_rewriter{false};
  // The TIP ignores it while number_rewriter is false (spec §20.7).
  bool calculator_rewriter{false};
  bool symbol_rewriter{false};
  std::string symbol_data_path;
  bool emoji_rewriter{false};
  bool emoji_trigger_search{true};
  int32_t emoji_max_candidates{12};
  int32_t emoji_trigger_min_query_length{1};
  std::string emoji_data_path;
  // M73 (docs/homophone-notes-spec.md section 6).
  bool homophone_notes{false};
  // M55 typoCorrection.*, which absorbs the M35 root typoCorrectionMode.
  RuntimeTypoCorrectionSettings typo_correction;
  // M35 typoMinCount.
  int32_t typo_min_count{3};
  RuntimeAutoWordSettings auto_word;
  RuntimeAutoUpdateSettings auto_update;
  // While enabled, the parsed values above are already the SafeMode ones: no
  // model, no learning, no AI (see ApplySafeModeOverrides in the .cpp).
  RuntimeSafeModeSettings safe_mode;
};

struct SettingsLoadResult {
  RuntimeSettings settings;
  SettingsLoadStatus status{SettingsLoadStatus::Missing};
  std::optional<std::string> error;
  std::optional<std::filesystem::path> quarantined_path;
  std::vector<std::string> profile_warnings;
};

class SettingsStore {
 public:
  explicit SettingsStore(std::filesystem::path settings_path);
  SettingsStore(std::filesystem::path settings_path, std::chrono::milliseconds file_lock_timeout);

  const std::filesystem::path& path() const { return settings_path_; }
  const RuntimeSettings& settings() const { return settings_; }
  const SettingsLoadResult& last_result() const { return last_result_; }

  struct PrivacyGuard {
    std::unique_lock<std::mutex> lock;
    core::PrivacyPolicy policy;
    bool privacy_mode_secure{true};  // As RuntimeSettings::privacy_mode_secure.
    // typo-correction-learning-spec section 12.14: false, when
    // learnPersonalPatterns is false or typo correction is off (enabled false
    // or mode off), stops ObserveTypo from accumulating pairs.
    bool typo_learning{false};
    bool exposure_trace_enabled{};
  };
  // Hold until the observation is recorded; the learning store is written after the release
  // (privacy-and-secure-input-spec section 5.1). Reload publishes under this same lock,
  // independently of model loading and the caller's config serialization lock.
  PrivacyGuard LockPrivacyPolicy() const;
  // RuntimeSettings::homophone_notes as of the last load, readable from any
  // query without the caller's config lock (homophone-notes-spec section 6).
  bool homophone_notes_enabled() const { return homophone_notes_.load(std::memory_order_acquire); }

  SettingsLoadResult Load();
  SettingsLoadResult Reload();
  // The settings as they stand on disk when the file has been written since
  // the last load, or nullopt when the loaded settings are already current or
  // the file cannot be read. Lets the Handshake reply answer from the file the
  // settings app just wrote, ahead of the UpdateConfig it sends next
  // (DEV-1143), without adopting them as the runtime settings: applying a
  // reload stays the caller-serialised job of UpdateConfig.
  std::optional<RuntimeSettings> SettingsWrittenAfterLoad();
  // Section 8.5.3: records SafeMode in settings.json, keeping every other key.
  // Under the file lock, merged into what is on disk and written atomically. A
  // file that is there but cannot be read or parsed is left alone (false): the
  // flag is not worth replacing settings the user may still recover. Does not
  // reload; the caller loads the result.
  bool PersistSafeModeEntered(const std::string& entered_at, int32_t crash_count);
  // Model-management spec section 7: append one completed benchmark, retaining
  // the newest seven canonical entries. Shares the settings-app file lock and
  // merges only history into the latest disk contents; never reloads runtime
  // settings or replaces an unreadable/invalid document.
  bool PersistBenchmarkResult(const std::string& path, const std::string& completed_at,
                              const ipc::BenchmarkModelResponse& response);

 private:
  static constexpr int64_t kNoWriteTime = (std::numeric_limits<int64_t>::min)();

  SettingsLoadResult LoadImpl(bool preserve_current_on_invalid);
  void PublishPrivacyPolicy();

  std::filesystem::path settings_path_;
  std::chrono::milliseconds file_lock_timeout_;
  // Written by LoadImpl, read without the caller's mutex by
  // SettingsWrittenAfterLoad, which must not block behind a model reload.
  std::atomic<int64_t> loaded_write_time_{kNoWriteTime};
  mutable std::mutex privacy_mutex_;
  core::PrivacyPolicy privacy_policy_{false, false, true};
  bool privacy_mode_secure_{false};
  bool typo_learning_{true};
  bool exposure_trace_enabled_{};
  std::atomic<bool> homophone_notes_{false};
  RuntimeSettings settings_;
  SettingsLoadResult last_result_;
  std::mutex peeked_mutex_;
  std::optional<RuntimeSettings> peeked_;
  int64_t peeked_write_time_{kNoWriteTime};
};

enum class PowerSource { Unknown, Ac, Battery };

struct InferenceThreadEnvironment {
  PowerSource power_source{PowerSource::Unknown};
  unsigned int hardware_concurrency{0};
};

// host-availability-spec section 8.5.3: overwrites the parsed values with the
// SafeMode ones (no model, NLL, AI, learning, typo correction or auto-word
// mining). Load applies it while safeMode.enabled is set; the Host's startup
// also applies it when it entered SafeMode but the reloaded file lost the flag.
void ApplySafeModeOverrides(RuntimeSettings& settings);
// The settings an engine config is built from outside UpdateConfig (at startup
// and on a power source change): while the engine is in SafeMode they carry
// the SafeMode values even when the held settings lost the flag (DEV-2091).
RuntimeSettings SettingsForEngineConfig(RuntimeSettings settings, bool engine_safe_mode);
// Section 8.5.3, for the reload right after PersistSafeModeEntered(entered_at):
// true when a writer outside the file lock replaced the file in between and the
// flag is gone, so the Host writes it once more (DEV-2165). A flag turned off
// on this same entry (enteredAt unchanged) is the user's clear, and a file that
// cannot be read is not written, so neither counts. A file that is gone is
// written again, as the entry itself creates a missing file.
bool SafeModeFlagLostAfterEntry(const SettingsLoadResult& reloaded, std::string_view entered_at);

// Sampled when runtime settings are applied; model reloads reuse the resolved value.
InferenceThreadEnvironment QueryInferenceThreadEnvironment();
using InferenceThreadEnvironmentProvider = std::function<InferenceThreadEnvironment()>;

EngineConfig ApplyRuntimeSettingsToEngineConfig(EngineConfig config,
                                                const RuntimeSettings& settings);
EngineConfig ApplyRuntimeSettingsToEngineConfig(
    EngineConfig config, const RuntimeSettings& settings, BackendKind auto_backend,
    const InferenceThreadEnvironmentProvider& provider = QueryInferenceThreadEnvironment);

}  // namespace azookey::host
