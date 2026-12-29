#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "azookey/core/PlatformPaths.h"

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

#include "azookey/host/SettingsStore.h"
#include "azookey/ipc/Json.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/AtomicFile.h"
#include "azookey/learning/FileLock.h"

namespace {

class ScopedTempDirectory {
 public:
  explicit ScopedTempDirectory(const char* name) {
    const auto base = std::filesystem::temp_directory_path();
#ifdef _WIN32
    const auto process_id = GetCurrentProcessId();
#else
    const auto process_id = getpid();
#endif
    for (int attempt = 0; attempt < 16; ++attempt) {
      path_ = base / (std::string(name) + "_" + std::to_string(process_id) + "_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      "_" + std::to_string(next_id_++));
      if (std::filesystem::create_directory(path_)) return;
    }
    throw std::runtime_error("Could not create a unique settings test directory");
  }

  ~ScopedTempDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  ScopedTempDirectory(const ScopedTempDirectory&) = delete;
  ScopedTempDirectory& operator=(const ScopedTempDirectory&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
  static inline std::atomic<uint64_t> next_id_{0};
};

void WriteText(const std::filesystem::path& path, const std::string& text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out << text;
}

// Closes the file before returning, so the test can remove its directory.
std::string ReadText(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(SettingsStoreTest, BodyLogPolicyDefaultsAndMalformedSettingsFailClosed) {
  struct Case {
    const char* json;
    bool secure;
    bool detailed;
    bool learning;
  };
  const Case cases[] = {
      {"{}", false, false, true},
      {R"({"privacy":{}})", false, false, true},
      {R"({"privacy":false})", true, false, false},
      {R"({"privacy":{"mode":12,"redactLogs":false}})", true, false, false},
      {R"({"privacy":{"mode":"unknown","redactLogs":false}})", true, false, false},
      {R"({"privacy":{"redactLogs":false}})", false, true, true},
      {R"({"privacy":{"mode":"normal","redactLogs":false}})", false, true, true},
      {R"({"privacy":{"mode":"offline","redactLogs":false}})", false, true, true},
      {R"({"privacy":{"mode":"secure","redactLogs":false}})", true, false, false},
      {R"({"privacy":{"mode":"private","redactLogs":false}})", false, false, false},
      {R"({"privacy":{"mode":"normal","redactLogs":"false"}})", false, false, true},
      {R"({"privacy":{"mode":"custom","redactLogs":false}})", false, false, false},
      {R"({"privacy":{"mode":"custom","redactLogs":false,"custom":false}})", false, false, false},
      {R"({"privacy":{"mode":"custom","redactLogs":false,"custom":{"detailedLogging":true}}})",
       false, true, false},
      {R"({"privacy":{"mode":"custom","redactLogs":false,"custom":{"detailedLogging":"true"}}})",
       false, false, false},
      {R"({"privacy":{"mode":"custom","redactLogs":true,"custom":{"detailedLogging":true}}})",
       false, false, false},
      {R"({"privacy":{"mode":"custom","custom":{"learning":true}}})", false, false, true},
      {R"({"privacy":{"mode":"custom","custom":{"learning":"true"}}})", false, false, false},
  };
  ScopedTempDirectory temp("azookey_settings_body_log_policy");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  for (const auto& item : cases) {
    SCOPED_TRACE(item.json);
    WriteText(path, item.json);
    azookey::host::SettingsStore store(path);
    const auto loaded = store.Load();
    EXPECT_EQ(loaded.settings.privacy_policy.secure, item.secure);
    EXPECT_EQ(store.LockPrivacyPolicy().privacy_mode_secure, item.secure);
    EXPECT_EQ(loaded.settings.privacy_policy.detailed_logging_allowed, item.detailed);
    EXPECT_EQ(loaded.settings.privacy_policy.learning_allowed, item.learning);
  }
  const auto malformed = azookey::core::ParsePrivacyPolicy(azookey::ipc::json::Value{});
  EXPECT_TRUE(malformed.secure);
  EXPECT_FALSE(malformed.detailed_logging_allowed);
  EXPECT_FALSE(malformed.learning_allowed);
}

TEST(SettingsStoreTest, SettingsWrittenAfterLoadReadsOnlyAheadOfTheLoadedFile) {
  ScopedTempDirectory temp("azookey_settings_written_after_load");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"maxCandidates":9})");
  azookey::host::SettingsStore store(path);
  store.Load();
  ASSERT_EQ(store.settings().max_candidates, 9);
  // Nothing newer than the load: the Handshake reply answers from memory.
  EXPECT_FALSE(store.SettingsWrittenAfterLoad().has_value());

  const auto stamp = std::filesystem::last_write_time(path);
  WriteText(path, R"({"maxCandidates":11})");
  std::filesystem::last_write_time(path, stamp + std::chrono::seconds(1));
  const auto written = store.SettingsWrittenAfterLoad();
  ASSERT_TRUE(written.has_value());
  EXPECT_EQ(written->max_candidates, 11);
  // Reading ahead of UpdateConfig must not adopt the file as runtime settings:
  // applying a reload stays that message's job, model reload and all.
  EXPECT_EQ(store.settings().max_candidates, 9);

  // An unparsable file is left alone rather than quarantined from this path,
  // and the caller keeps the settings it already had.
  WriteText(path, "{");
  std::filesystem::last_write_time(path, stamp + std::chrono::seconds(2));
  EXPECT_FALSE(store.SettingsWrittenAfterLoad().has_value());
  EXPECT_TRUE(std::filesystem::exists(path));
  EXPECT_FALSE(std::filesystem::exists(dir / "settings.json.invalid"));

  // A file that disappears mid-save is not a reason to fall back to defaults.
  std::filesystem::remove(path);
  EXPECT_FALSE(store.SettingsWrittenAfterLoad().has_value());
  EXPECT_EQ(store.settings().max_candidates, 9);
}

TEST(SettingsStoreTest, SecureAppsNormalizeAndMalformedPrivacyFallsBackToDefaults) {
  ScopedTempDirectory temp("azookey_settings_secure_apps");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  azookey::host::SettingsStore store(path);
  const auto loaded = store.Load();
  EXPECT_TRUE(loaded.settings.secure_apps.empty());
  EXPECT_TRUE(loaded.settings.show_secure_indicator);

  WriteText(path, R"({"privacy":{"secureApps":["KeePassXC.EXE","",3,"vault.exe"]}})");
  const auto parsed = store.Reload();
  // Names are lowercased at this boundary and non-string entries are dropped,
  // so an entry a user typed in the wrong case still matches.
  EXPECT_EQ(parsed.settings.secure_apps, (std::vector<std::string>{"keepassxc.exe", "vault.exe"}));

  // Anything that is not a list of names degrades to "bundled defaults only"
  // rather than to no secure detection, and never stops the host from loading.
  for (const auto* text :
       {R"({})", R"({"privacy":false})", R"({"privacy":{"secureApps":"keepass.exe"}})",
        R"({"privacy":{"secureApps":{}}})", R"({"privacy":{}})"}) {
    WriteText(path, text);
    EXPECT_TRUE(store.Reload().settings.secure_apps.empty()) << text;
  }

  for (const auto* text : {R"({"privacy":{"showSecureIndicator":"yes"}})",
                           R"({"privacy":{"showSecureIndicator":1}})", R"({"privacy":{}})"}) {
    WriteText(path, text);
    EXPECT_TRUE(store.Reload().settings.show_secure_indicator) << text;
  }
  WriteText(path, R"({"privacy":{"showSecureIndicator":false}})");
  EXPECT_FALSE(store.Reload().settings.show_secure_indicator);
}

TEST(SettingsStoreTest, AutoSecureInputOnlyExplicitFalseDisablesAndMalformedReloadRestoresIt) {
  ScopedTempDirectory temp("azookey_settings_auto_secure_input");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  EXPECT_TRUE(store.Load().settings.auto_secure_input);
  for (const auto* text :
       {R"({})", R"({"privacy":{}})", R"({"privacy":{"autoSecureInput":true}})",
        R"({"privacy":{"autoSecureInput":"false"}})", R"({"privacy":{"autoSecureInput":0}})",
        R"({"privacy":{"autoSecureInput":null}})", R"({"privacy":false})", "{"}) {
    SCOPED_TRACE(text);
    WriteText(path, R"({"privacy":{"autoSecureInput":false}})");
    EXPECT_FALSE(store.Reload().settings.auto_secure_input);
    WriteText(path, text);
    EXPECT_TRUE(store.Reload().settings.auto_secure_input);
    EXPECT_TRUE(store.settings().auto_secure_input);
  }
}

// M70 and M75 (docs/input-style-spec.md §2): the five styles are read as they are; any
// other value, a non-string and an absent key are default. Each of those comes
// right after a style other than default, so keeping the previous value fails.
TEST(SettingsStoreTest, InputStyleReadsTheFiveStylesAndDefaultsOtherValues) {
  ScopedTempDirectory temp("azookey_settings_input_style");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  EXPECT_EQ(store.Load().settings.input_style, "default");
  for (const auto& [text, style] : {
           std::pair{R"({"inputStyle":"azik"})", "azik"},
           std::pair{R"({"inputStyle":"AZIK"})", "default"},
           std::pair{R"({"inputStyle":"kanaJis"})", "kanaJis"},
           std::pair{R"({"inputStyle":1})", "default"},
           std::pair{R"({"inputStyle":"custom"})", "custom"},
           std::pair{R"({})", "default"},
           std::pair{R"({"inputStyle":"kanaUs"})", "kanaUs"},
           std::pair{R"({"inputStyle":"unknown"})", "default"},
           std::pair{R"({"inputStyle":"default"})", "default"},
       }) {
    WriteText(path, text);
    EXPECT_EQ(store.Reload().settings.input_style, style) << text;
  }
}

TEST(SettingsStoreTest, CrashConsentRequiresExplicitLocalAndMalformedReloadDisablesIt) {
  ScopedTempDirectory temp("azookey_settings_crash_consent");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  azookey::host::SettingsStore store(path);
  EXPECT_EQ(store.Load().settings.crash_report_consent, "off");
  for (const auto* text :
       {R"({})", R"({"privacy":false})", R"({"privacy":{"crashReportConsent":true}})",
        R"({"privacy":{"crashReportConsent":"unknown"}})",
        R"({"privacy":{"crashReportConsent":"off"}})"}) {
    WriteText(path, text);
    EXPECT_EQ(store.Reload().settings.crash_report_consent, "off") << text;
  }
  WriteText(path,
            R"({"logLevel":"debug","privacy":{"mode":"private","crashReportConsent":"local"}})");
  const auto enabled = store.Reload();
  EXPECT_EQ(enabled.settings.crash_report_consent, "local");
  EXPECT_TRUE(enabled.settings.ai_privacy.ai);
  EXPECT_FALSE(enabled.settings.ai_privacy.external);
  WriteText(path, "{");
  const auto invalid = store.Reload();
  EXPECT_EQ(invalid.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_EQ(invalid.settings.crash_report_consent, "off");
  EXPECT_EQ(store.settings().crash_report_consent, "off");
  EXPECT_EQ(invalid.settings.log_level, "debug");
}

// DEV-1934: the update check reaches the network only when opted in under a mode that allows
// it. An invalid reload keeps the last-good opt-in but publishes secure (fail closed), which
// the Host's UpdateChecker reads through LockPrivacyPolicy.
TEST(SettingsStoreTest, UpdateCheckIsOptInAndStopsUnderOfflineSecureOrInvalidSettings) {
  ScopedTempDirectory temp("azookey_settings_update_check");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  const auto enabled_for = [&](const char* text) {
    WriteText(path, text);
    const auto result = store.Reload();
    EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Loaded) << text;
    return azookey::host::ApplyRuntimeSettingsToEngineConfig({}, result.settings)
        .auto_update_enabled;
  };
  EXPECT_FALSE(azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.Load().settings)
                   .auto_update_enabled);
  EXPECT_FALSE(enabled_for(R"({})"));
  EXPECT_FALSE(enabled_for(R"({"autoUpdate":{"enabled":false}})"));
  EXPECT_TRUE(enabled_for(R"({"autoUpdate":{"enabled":true}})"));
  EXPECT_TRUE(enabled_for(R"({"autoUpdate":{"enabled":true},"privacy":{"mode":"normal"}})"));
  EXPECT_TRUE(enabled_for(R"({"autoUpdate":{"enabled":true},"privacy":{"mode":"private"}})"));
  EXPECT_FALSE(enabled_for(R"({"autoUpdate":{"enabled":true},"privacy":{"mode":"offline"}})"));
  EXPECT_FALSE(enabled_for(R"({"autoUpdate":{"enabled":true},"privacy":{"mode":"secure"}})"));
  // custom's externalAi is about the AI backend and does not decide the update check.
  EXPECT_TRUE(enabled_for(
      R"({"autoUpdate":{"enabled":true},"privacy":{"mode":"custom","custom":{"externalAi":false}}})"));

  EXPECT_TRUE(enabled_for(R"({"autoUpdate":{"enabled":true}})"));
  EXPECT_FALSE(store.LockPrivacyPolicy().privacy_mode_secure);
  WriteText(path, "{");
  const auto invalid = store.Reload();
  EXPECT_EQ(invalid.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_TRUE(store.LockPrivacyPolicy().privacy_mode_secure);
  EXPECT_FALSE(
      azookey::host::ApplyRuntimeSettingsToEngineConfig({}, invalid.settings).auto_update_enabled);
}

TEST(SettingsStoreTest, AiPrivacyAndTimeoutAreAppliedAndBounded) {
  ScopedTempDirectory temp("azookey_settings_ai_privacy");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"openAiTimeoutMs":2500,"privacy":{"mode":"private"}})");
  azookey::host::SettingsStore store(path);
  auto result = store.Load();
  EXPECT_EQ(result.settings.open_ai_timeout_ms, 2500);
  EXPECT_TRUE(result.settings.ai_privacy.ai);
  EXPECT_FALSE(result.settings.ai_privacy.external);
  WriteText(path, R"({"openAiTimeoutMs":999999,"privacy":{"mode":"secure"}})");
  result = store.Reload();
  EXPECT_EQ(result.settings.open_ai_timeout_ms, 120000);
  EXPECT_FALSE(result.settings.ai_privacy.ai);
  WriteText(path, R"({"openAiTimeoutMs":"invalid","privacy":{"mode":false}})");
  result = store.Reload();
  EXPECT_EQ(result.settings.open_ai_timeout_ms, 30000);
  EXPECT_FALSE(result.settings.ai_privacy.external);
}

// ai-backend-spec section 14.2: external AI needs privacy.externalAiConsent,
// and a missing file or an older file without the key has none.
TEST(SettingsStoreTest, ExternalAiNeedsExplicitConsent) {
  ScopedTempDirectory temp("azookey_settings_external_ai_consent");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  auto result = store.Load();
  ASSERT_EQ(result.status, azookey::host::SettingsLoadStatus::Missing);
  EXPECT_TRUE(result.settings.ai_privacy.ai);
  EXPECT_FALSE(result.settings.ai_privacy.external);
  for (const auto* text :
       {R"({"aiBackend":"openai"})", R"({"aiBackend":"openai","privacy":{"mode":"normal"}})",
        R"({"aiBackend":"openai","privacy":{"externalAiConsent":false}})"}) {
    WriteText(path, text);
    result = store.Reload();
    EXPECT_TRUE(result.settings.ai_privacy.ai) << text;
    EXPECT_FALSE(result.settings.ai_privacy.external) << text;
  }
  WriteText(path, R"({"aiBackend":"openai","privacy":{"externalAiConsent":true}})");
  result = store.Reload();
  EXPECT_TRUE(result.settings.ai_privacy.ai);
  EXPECT_TRUE(result.settings.ai_privacy.external);
}

TEST(SettingsStoreTest, LoadsCommonProfilesAndReloadKeepsPreviousSnapshotImmutable) {
  ScopedTempDirectory temp("azookey_settings_profiles");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"predictionEnabled":false,"profilesByApp":{
    "default":{"learningEnabled":false},"code.exe":{"style":"technical","bad":true}}})");
  azookey::host::SettingsStore store(path);
  const auto loaded = store.Load();
  ASSERT_EQ(loaded.status, azookey::host::SettingsLoadStatus::Loaded);
  ASSERT_FALSE(loaded.profile_warnings.empty());
  const azookey::core::ForegroundApp app{"CODE.EXE", "", true};
  const azookey::ipc::json::Value first(loaded.settings.AppProfiles().Resolve(app));
  EXPECT_EQ(first.GetString("style"), "technical");
  EXPECT_EQ(first.GetBool("predictionEnabled"), false);
  EXPECT_EQ(first.GetBool("learningEnabled"), false);
  WriteText(path, R"({"profilesByApp":{"code.exe":{"style":"polite"}}})");
  const auto reloaded = store.Reload();
  EXPECT_EQ(
      azookey::ipc::json::Value(reloaded.settings.AppProfiles().Resolve(app)).GetString("style"),
      "polite");
  EXPECT_EQ(
      azookey::ipc::json::Value(loaded.settings.AppProfiles().Resolve(app)).GetString("style"),
      "technical");
}

TEST(SettingsStoreTest, MissingFileUsesSchemaDefaults) {
  ScopedTempDirectory temp("azookey_settings_missing");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  azookey::host::SettingsStore store(path);

  const auto result = store.Load();

  EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Missing);
  EXPECT_EQ(result.settings.input_mode, "hiragana");
  EXPECT_FALSE(result.settings.live_conversion);
  EXPECT_FALSE(result.settings.number_rewriter);
  EXPECT_FALSE(result.settings.katakana_rewriter);
  EXPECT_FALSE(result.settings.date_time_rewriter);
  EXPECT_FALSE(result.settings.calculator_rewriter);
  EXPECT_EQ(result.settings.nll, azookey::host::NllConfig{});
  EXPECT_EQ(result.settings.inference_threads, 0);
  EXPECT_EQ(result.settings.max_candidates, 9);
  EXPECT_EQ(result.settings.max_context_length, 30);
  EXPECT_TRUE(result.settings.prediction_enabled);
  EXPECT_TRUE(result.settings.privacy_policy.learning_allowed);
  EXPECT_EQ(result.settings.backend_preference, "auto");
  EXPECT_TRUE(result.settings.model.enabled);
  EXPECT_TRUE(result.settings.model.auto_load_on_host_start);
}

TEST(SettingsStoreTest, NllSettingsClampAndReachEngineConfig) {
  ScopedTempDirectory temp("azookey_settings_nll");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"reranker":{"nllRerankEnabled":true,"nllTopK":1e30,
      "nllWeight":-2,"nllBudgetMs":1,"nllFailureThreshold":100}})");
  azookey::host::SettingsStore store(path);
  const auto result = store.Load();
  ASSERT_EQ(result.status, azookey::host::SettingsLoadStatus::Loaded);
  // On AC, so the power lane leaves NLL on whatever the test machine runs on.
  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      {}, result.settings, azookey::host::BackendKind::Cpu,
      [] { return azookey::host::InferenceThreadEnvironment{azookey::host::PowerSource::Ac, 8}; });
  EXPECT_TRUE(config.nll.enabled);
  EXPECT_EQ(config.nll.top_k, 16);
  EXPECT_EQ(config.nll.weight, 0.0);
  EXPECT_EQ(config.nll.budget_ms, 5);
  EXPECT_EQ(config.nll.failure_threshold, 10);
  WriteText(path, R"({"reranker":{"nllRerankEnabled":"true","nllTopK":1.5,
      "nllWeight":"bad","nllBudgetMs":null,"nllFailureThreshold":false}})");
  EXPECT_EQ(store.Reload().settings.nll, azookey::host::NllConfig{});
}

TEST(SettingsStoreTest, TinyRerankerSettingsClampAndReachEngineConfig) {
  ScopedTempDirectory temp("azookey_settings_tiny_reranker");
  const auto path = temp.path() / "settings.json";
  WriteText(path, R"({"reranker":{"tinyNeuralEnabled":true,"tinyNeuralModelPath":"tiny.onnx",
      "tinyNeuralTimeoutMs":99,"tinyNeuralFailureThreshold":-5}})");
  azookey::host::SettingsStore store(path);
  const auto result = store.Load();
  ASSERT_EQ(result.status, azookey::host::SettingsLoadStatus::Loaded);
  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, result.settings);
  EXPECT_TRUE(config.tiny_reranker.enabled);
  EXPECT_EQ(config.tiny_reranker.model_path, "tiny.onnx");
  EXPECT_EQ(config.tiny_reranker.timeout_ms, 20);
  EXPECT_EQ(config.tiny_reranker.failure_threshold, 1);

  WriteText(path, R"({"reranker":{"tinyNeuralEnabled":"true","tinyNeuralModelPath":3,
      "tinyNeuralTimeoutMs":18.5,"tinyNeuralFailureThreshold":null}})");
  EXPECT_EQ(store.Reload().settings.tiny_reranker, azookey::reranker::TinyRerankerConfig{});
  WriteText(path, "{}");
  EXPECT_EQ(store.Reload().settings.tiny_reranker, azookey::reranker::TinyRerankerConfig{});
}

TEST(SettingsStoreTest, ExposureTraceOptInDefaultsOffAndUpdatesEngineAndPrivacyGuard) {
  ScopedTempDirectory temp("azookey_settings_exposure_trace");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  EXPECT_FALSE(store.Load().settings.exposure_trace_enabled);
  EXPECT_FALSE(store.LockPrivacyPolicy().exposure_trace_enabled);

  WriteText(path, R"({"reranker":{"exposureTraceEnabled":true}})");
  auto settings = store.Reload().settings;
  EXPECT_TRUE(settings.exposure_trace_enabled);
  EXPECT_TRUE(store.LockPrivacyPolicy().exposure_trace_enabled);
  auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, settings);
  EXPECT_TRUE(config.exposure_trace_enabled);
  EXPECT_FALSE(config.tiny_reranker.enabled);

  WriteText(path, R"({"reranker":{"exposureTraceEnabled":false,"tinyNeuralEnabled":true}})");
  settings = store.Reload().settings;
  config = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, settings);
  EXPECT_FALSE(config.exposure_trace_enabled);
  EXPECT_FALSE(store.LockPrivacyPolicy().exposure_trace_enabled);
  EXPECT_TRUE(config.tiny_reranker.enabled);

  WriteText(path, R"({"reranker":{"exposureTraceEnabled":"true"}})");
  EXPECT_FALSE(store.Reload().settings.exposure_trace_enabled);
  EXPECT_FALSE(store.LockPrivacyPolicy().exposure_trace_enabled);
}

TEST(SettingsStoreTest, PartialFileFillsDefaultsAndAppliesEngineConfig) {
  ScopedTempDirectory temp("azookey_settings_partial");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({
    "liveConversion": true,
    "numberRewriter": true,
    "katakanaRewriter": true,
    "dateTimeRewriter": true,
    "calculatorRewriter": true,
    "symbolRewriter": true,
    "emojiRewriter": true,
    "emojiTriggerSearch": false,
    "emojiMaxCandidates": 99,
    "emojiTriggerMinQueryLength": 0,
    "symbolDataPath": "C:/data/記号.tsv",
    "emojiDataPath": "C:/data/絵文字.tsv",
    "inferenceThreads": 6,
    "maxCandidates": 12,
    "maxContextLength": 20,
    "predictionEnabled": false,
    "backendPreference": "cuda",
    "model": {
      "selectedPath": "C:/models/zenz-v3.gguf",
      "nGpuLayers": 12
    }
  })");

  azookey::host::SettingsStore store(path);
  const auto result = store.Load();

  EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_EQ(result.settings.input_mode, "hiragana");
  EXPECT_TRUE(result.settings.live_conversion);
  EXPECT_TRUE(result.settings.number_rewriter);
  EXPECT_TRUE(result.settings.katakana_rewriter);
  EXPECT_TRUE(result.settings.date_time_rewriter);
  EXPECT_TRUE(result.settings.calculator_rewriter);
  EXPECT_TRUE(result.settings.symbol_rewriter);
  EXPECT_TRUE(result.settings.emoji_rewriter);
  EXPECT_FALSE(result.settings.emoji_trigger_search);
  EXPECT_EQ(result.settings.emoji_max_candidates, 50);
  EXPECT_EQ(result.settings.emoji_trigger_min_query_length, 1);
  EXPECT_EQ(result.settings.inference_threads, 6);
  EXPECT_EQ(result.settings.max_candidates, 12);
  EXPECT_EQ(result.settings.max_context_length, 20);
  EXPECT_FALSE(result.settings.prediction_enabled);
  EXPECT_EQ(result.settings.backend_preference, "cuda");
  EXPECT_EQ(result.settings.model.selected_path, "C:/models/zenz-v3.gguf");
  EXPECT_EQ(result.settings.model.n_gpu_layers, 12);
  EXPECT_TRUE(result.settings.model.auto_load_on_host_start);

  azookey::host::EngineConfig config;
  config = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, result.settings);
  EXPECT_TRUE(config.enable_live_conversion);
  EXPECT_TRUE(config.rewriters.symbol_enabled);
  EXPECT_TRUE(config.rewriters.emoji_enabled);
  EXPECT_FALSE(config.rewriters.trigger_enabled);
  EXPECT_EQ(config.rewriters.symbol_path, azookey::core::Utf8Path("C:/data/記号.tsv"));
  EXPECT_EQ(config.rewriters.emoji_path, azookey::core::Utf8Path("C:/data/絵文字.tsv"));
  EXPECT_EQ(config.backend, azookey::host::BackendKind::Cuda);
  EXPECT_EQ(config.model_path, "C:/models/zenz-v3.gguf");
  ASSERT_TRUE(config.n_gpu_layers.has_value());
  EXPECT_EQ(*config.n_gpu_layers, 12);
  ASSERT_TRUE(config.inference_threads.has_value());
  EXPECT_EQ(*config.inference_threads, 6);
  EXPECT_EQ(config.max_candidates, 12u);
  EXPECT_EQ(config.max_context_length, 20u);
}

TEST(SettingsStoreTest, DynamicPunctuationSettingsDefaultAndValidation) {
  ScopedTempDirectory temp("azookey_settings_dynamic_punctuation");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"liveConversion":true})");
  azookey::host::SettingsStore store(path);
  auto result = store.Load();
  EXPECT_FALSE(result.settings.dynamic_punctuation);
  EXPECT_EQ(result.settings.dynamic_punctuation_style, "ja");
  EXPECT_EQ(result.settings.dynamic_punctuation_stability, "onPause");
  EXPECT_EQ(result.settings.dynamic_punctuation_idle_ms, 400);
  EXPECT_DOUBLE_EQ(result.settings.segment_boundary_confidence, 0.5);

  WriteText(path, R"({"liveConversion":true,"dynamicPunctuation":true,
    "dynamicPunctuationStyle":"fullwidth_latin","dynamicPunctuationStability":"eager",
    "dynamicPunctuationIdleMs":250,"segmentBoundaryConfidence":0.75,
    "punctuationRulesPath":"C:/rules/custom.tsv"})");
  result = store.Reload();
  EXPECT_TRUE(result.settings.dynamic_punctuation);
  EXPECT_EQ(result.settings.dynamic_punctuation_style, "fullwidth_latin");
  EXPECT_EQ(result.settings.dynamic_punctuation_stability, "eager");
  EXPECT_EQ(result.settings.dynamic_punctuation_idle_ms, 250);
  EXPECT_DOUBLE_EQ(result.settings.segment_boundary_confidence, 0.75);
  EXPECT_EQ(result.settings.punctuation_rules_path, "C:/rules/custom.tsv");
  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, result.settings);
  EXPECT_TRUE(config.dynamic_punctuation);
  EXPECT_DOUBLE_EQ(config.segment_boundary_confidence, 0.75);
  EXPECT_EQ(config.punctuation_rules_path, "C:/rules/custom.tsv");

  WriteText(path, R"({"dynamicPunctuation":true,"dynamicPunctuationStyle":"invalid",
    "dynamicPunctuationStability":"invalid","dynamicPunctuationIdleMs":0,
    "segmentBoundaryConfidence":2})");
  result = store.Reload();
  EXPECT_TRUE(result.settings.dynamic_punctuation);
  EXPECT_EQ(result.settings.dynamic_punctuation_style, "ja");
  EXPECT_EQ(result.settings.dynamic_punctuation_stability, "onPause");
  EXPECT_EQ(result.settings.dynamic_punctuation_idle_ms, 400);
  EXPECT_DOUBLE_EQ(result.settings.segment_boundary_confidence, 0.5);
}

TEST(SettingsStoreTest, ModelBlockOverridesRootBackendAndCanDisableModel) {
  ScopedTempDirectory temp("azookey_settings_model_override");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({
    "backendPreference": "cuda",
    "model": {
      "enabled": false,
      "backendPreference": "cpu",
      "selectedPath": "C:/models/ignored.gguf",
      "autoLoadOnHostStart": false
    }
  })");

  azookey::host::SettingsStore store(path);
  const auto result = store.Load();
  azookey::host::EngineConfig config;
  config.model_path = "C:/models/existing.gguf";
  config = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, result.settings);

  EXPECT_FALSE(result.settings.model.enabled);
  EXPECT_FALSE(result.settings.model.auto_load_on_host_start);
  EXPECT_EQ(config.backend, azookey::host::BackendKind::Cpu);
  EXPECT_TRUE(config.model_path.empty());
  EXPECT_FALSE(config.n_gpu_layers.has_value());
  // M45 section 5.2: both keys present is flagged so the Host can warn.
  EXPECT_TRUE(result.settings.backend_preference_conflict);
}

TEST(SettingsStoreTest, InlineEnglishKeysReachTheEngineConfigAndRejectBadValues) {
  ScopedTempDirectory temp("azookey_settings_inline_english");
  const auto path = temp.path() / "settings.json";
  WriteText(path, R"({
    "inlineEnglishCandidates": true,
    "inlineEnglishCaseVariants": false,
    "fullWidthEnglishCandidate": true,
    "inlineEnglishMinLength": 3,
    "inlineEnglishPromoteThreshold": 0.25,
    "inlineEnglishDictionary": true,
    "inlineEnglishDictionaryPath": "C:/dict/words.tsv"
  })");
  azookey::host::SettingsStore store(path);
  const auto loaded = store.Load();
  EXPECT_TRUE(loaded.settings.inline_english_candidates);
  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      azookey::host::EngineConfig{}, loaded.settings);
  EXPECT_FALSE(config.english.case_variants);
  EXPECT_TRUE(config.english.full_width);
  EXPECT_EQ(config.english.min_length, 3u);
  EXPECT_DOUBLE_EQ(config.english.promote_threshold, 0.25);
  EXPECT_TRUE(config.english.dictionary_enabled);
  EXPECT_EQ(config.english.dictionary_path, "C:/dict/words.tsv");

  WriteText(path, R"({"inlineEnglishMinLength": 0, "inlineEnglishPromoteThreshold": 1.5,
                      "inlineEnglishCaseVariants": "yes"})");
  const auto fallback = azookey::host::SettingsStore(path).Load().settings.english;
  EXPECT_EQ(fallback.min_length, 2u);
  EXPECT_DOUBLE_EQ(fallback.promote_threshold, 0.6);
  EXPECT_TRUE(fallback.case_variants);
}

TEST(SettingsStoreTest, BackendPreferenceConflictNeedsBothKeys) {
  ScopedTempDirectory temp("azookey_settings_backend_conflict");
  const auto path = temp.path() / "settings.json";
  for (const char* json :
       {R"({"backendPreference":"cuda"})", R"({"model":{"backendPreference":"cpu"}})",
        R"({"backendPreference":"cuda","model":{"enabled":true}})"}) {
    WriteText(path, json);
    azookey::host::SettingsStore store(path);
    EXPECT_FALSE(store.Load().settings.backend_preference_conflict) << json;
  }
}

TEST(SettingsStoreTest, VulkanPreferenceAndAutoResolveAgainstBuildDefault) {
  azookey::host::RuntimeSettings settings;
  azookey::host::EngineConfig config;
  settings.model.backend_preference = "vulkan";
  auto resolved = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      config, settings, azookey::host::BackendKind::Cpu);
  EXPECT_EQ(resolved.backend, azookey::host::BackendKind::Vulkan);

  settings.model.backend_preference = "auto";
  resolved = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, settings,
                                                               azookey::host::BackendKind::Vulkan);
  EXPECT_EQ(resolved.backend, azookey::host::BackendKind::Vulkan);

  settings.model.backend_preference = "cpu";
  resolved = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, settings,
                                                               azookey::host::BackendKind::Vulkan);
  EXPECT_EQ(resolved.backend, azookey::host::BackendKind::Cpu);
}

TEST(SettingsStoreTest, EmptySelectedPathClearsExistingModelPath) {
  azookey::host::RuntimeSettings settings;
  settings.model.enabled = true;
  settings.model.selected_path.clear();

  azookey::host::EngineConfig config;
  config.model_path = "C:/models/existing.gguf";
  config.n_gpu_layers = 12;

  config = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, settings);

  EXPECT_TRUE(config.model_path.empty());
  EXPECT_FALSE(config.n_gpu_layers.has_value());
}

TEST(SettingsStoreTest, AutoBackendCanUseExplicitDefaultBackend) {
  azookey::host::RuntimeSettings settings;
  settings.backend_preference = "auto";

  azookey::host::EngineConfig config;
  config.backend = azookey::host::BackendKind::Cuda;

  auto legacy_fallback = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, settings);
  EXPECT_EQ(legacy_fallback.backend, azookey::host::BackendKind::Cuda);

  auto explicit_default = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      config, settings, azookey::host::BackendKind::Cpu);
  EXPECT_EQ(explicit_default.backend, azookey::host::BackendKind::Cpu);
}

TEST(SettingsStoreTest, NumericInferenceSettingsRejectWrongTypesAndOutOfRangeValues) {
  ScopedTempDirectory temp("azookey_settings_inference_numeric");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({
    "inferenceThreads": -5,
    "maxCandidates": 100,
    "maxContextLength": -1
  })");

  azookey::host::SettingsStore store(path);
  auto result = store.Load();
  EXPECT_EQ(result.settings.inference_threads, 0);
  EXPECT_EQ(result.settings.max_candidates, 9);
  EXPECT_EQ(result.settings.max_context_length, 30);

  WriteText(path, R"({
    "inferenceThreads": "8",
    "maxCandidates": 3.5,
    "maxContextLength": false
  })");
  result = store.Reload();
  EXPECT_EQ(result.settings.inference_threads, 0);
  EXPECT_EQ(result.settings.max_candidates, 9);
  EXPECT_EQ(result.settings.max_context_length, 30);
}

TEST(SettingsStoreTest, AutomaticInferenceThreadsFollowPowerProfile) {
  using namespace azookey::host;
  for (const auto source : {PowerSource::Ac, PowerSource::Battery, PowerSource::Unknown}) {
    for (const unsigned int cpus : {0u, 1u, 2u, 3u, 4u, 7u, 8u, 16u}) {
      for (const std::string profile : {"auto", "performance", "battery_saver"}) {
        SCOPED_TRACE(profile + ": cpus=" + std::to_string(cpus));
        RuntimeSettings settings;
        settings.power_profile = profile;
        const auto provider = [=] { return InferenceThreadEnvironment{source, cpus}; };
        const auto config =
            ApplyRuntimeSettingsToEngineConfig({}, settings, BackendKind::Cpu, provider);
        const unsigned int target = profile == "performance"         ? 8u
                                    : profile == "battery_saver"     ? 2u
                                    : source == PowerSource::Ac      ? 8u
                                    : source == PowerSource::Battery ? 2u
                                                                     : 4u;
        const auto expected = cpus == 0 ? 1u : cpus < target ? cpus : target;
        EXPECT_EQ(config.inference_threads, static_cast<int32_t>(expected));
      }
    }
  }
}

TEST(SettingsStoreTest, NllRerankFollowsThePowerLane) {
  using namespace azookey::host;
  struct Case {
    std::string profile;
    PowerSource source;
    bool nll_enabled;
  };
  for (const auto& c :
       {Case{"auto", PowerSource::Ac, true}, Case{"auto", PowerSource::Unknown, true},
        Case{"auto", PowerSource::Battery, false}, Case{"performance", PowerSource::Battery, true},
        Case{"battery_saver", PowerSource::Ac, false}}) {
    RuntimeSettings settings;
    settings.power_profile = c.profile;
    settings.nll.enabled = true;
    const auto config = ApplyRuntimeSettingsToEngineConfig(
        {}, settings, BackendKind::Cpu, [&] { return InferenceThreadEnvironment{c.source, 8}; });
    EXPECT_EQ(config.nll.enabled, c.nll_enabled) << c.profile;
    EXPECT_EQ(config.inference_lane, c.nll_enabled ? InferenceLane::Heavy : InferenceLane::Fast)
        << c.profile;
  }

  // A user who left NLL off keeps it off on AC as well.
  RuntimeSettings settings;
  const auto config = ApplyRuntimeSettingsToEngineConfig({}, settings, BackendKind::Cpu, [] {
    return InferenceThreadEnvironment{PowerSource::Ac, 8};
  });
  EXPECT_FALSE(config.nll.enabled);
  EXPECT_EQ(config.inference_lane, InferenceLane::Heavy);
}

// DEV-1599: the lane is resolved whether or not NLL is on, so the Fast lane's single Zenzai beam
// follows the battery with the default settings.
TEST(SettingsStoreTest, PowerLaneIsResolvedWithNllOff) {
  using namespace azookey::host;
  for (const auto source : {PowerSource::Ac, PowerSource::Battery, PowerSource::Unknown}) {
    RuntimeSettings settings;
    ASSERT_FALSE(settings.nll.enabled);
    const auto config = ApplyRuntimeSettingsToEngineConfig(
        {}, settings, BackendKind::Cpu, [&] { return InferenceThreadEnvironment{source, 8}; });
    EXPECT_EQ(config.inference_lane,
              source == PowerSource::Battery ? InferenceLane::Fast : InferenceLane::Heavy);
  }
}

TEST(SettingsStoreTest, PowerProfileDecidesTheLaneWithoutQueryingTheEnvironment) {
  using namespace azookey::host;
  for (const std::string profile : {"performance", "battery_saver"}) {
    RuntimeSettings settings;
    settings.power_profile = profile;
    settings.nll.enabled = true;
    settings.inference_threads = 4;
    const auto config = ApplyRuntimeSettingsToEngineConfig({}, settings, BackendKind::Cpu, [] {
      ADD_FAILURE() << "an explicit power profile must not query the environment";
      return InferenceThreadEnvironment{PowerSource::Battery, 1};
    });
    EXPECT_EQ(config.nll.enabled, profile == "performance");
  }
}

TEST(SettingsStoreTest, ExplicitInferenceThreadsOverrideEnvironmentWithoutQueryingIt) {
  using namespace azookey::host;
  for (const std::string profile : {"auto", "performance", "battery_saver"}) {
    for (int32_t threads = 1; threads <= 8; ++threads) {
      RuntimeSettings settings;
      settings.power_profile = profile;
      settings.inference_threads = threads;
      // `auto` samples the power source for the lane only; the explicit count still wins.
      const auto config =
          ApplyRuntimeSettingsToEngineConfig({}, settings, BackendKind::Cpu, [&profile] {
            if (profile != "auto") {
              ADD_FAILURE() << "an explicit power profile must not query the environment";
            }
            return InferenceThreadEnvironment{PowerSource::Battery, 1};
          });
      EXPECT_EQ(config.inference_threads, threads);
    }
  }
}

TEST(SettingsStoreTest, ReloadResamplesPowerSourceAndHonorsNewExplicitThreads) {
  using namespace azookey::host;
  ScopedTempDirectory temp("azookey_settings_power_reload");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"powerProfile":"auto","inferenceThreads":0})");
  SettingsStore store(path);
  PowerSource source = PowerSource::Ac;
  const auto provider = [&] { return InferenceThreadEnvironment{source, 6}; };
  const auto loaded = store.Load();
  ASSERT_EQ(loaded.status, SettingsLoadStatus::Loaded);
  auto config = ApplyRuntimeSettingsToEngineConfig({}, loaded.settings, BackendKind::Cpu, provider);
  EXPECT_EQ(config.inference_threads, 6);
  source = PowerSource::Battery;
  const auto reloaded = store.Reload();
  ASSERT_EQ(reloaded.status, SettingsLoadStatus::Loaded);
  config =
      ApplyRuntimeSettingsToEngineConfig(config, reloaded.settings, BackendKind::Cpu, provider);
  EXPECT_EQ(config.inference_threads, 2);
  WriteText(path, R"({"powerProfile":"battery_saver","inferenceThreads":8})");
  const auto explicit_settings = store.Reload();
  ASSERT_EQ(explicit_settings.status, SettingsLoadStatus::Loaded);
  config = ApplyRuntimeSettingsToEngineConfig(config, explicit_settings.settings, BackendKind::Cpu,
                                              provider);
  EXPECT_EQ(config.inference_threads, 8);
}

TEST(SettingsStoreTest, InvalidJsonIsQuarantinedAndDefaultsContinue) {
  ScopedTempDirectory temp("azookey_settings_invalid");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, "{ invalid json");

  azookey::host::SettingsStore store(path);
  const auto result = store.Load();

  EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Invalid);
  ASSERT_TRUE(result.error.has_value());
  ASSERT_TRUE(result.quarantined_path.has_value());
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_TRUE(std::filesystem::exists(*result.quarantined_path));
  EXPECT_FALSE(result.settings.live_conversion);
  EXPECT_TRUE(result.settings.prediction_enabled);
}

TEST(SettingsStoreTest, ReadFailureDoesNotQuarantineFile) {
#ifndef _WIN32
  if (geteuid() == 0) {
    GTEST_SKIP() << "root bypasses file permissions, so chmod(0) cannot simulate a read failure";
  }
#endif
  ScopedTempDirectory temp("azookey_settings_read_failure");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"liveConversion":true})");

#ifdef _WIN32
  HANDLE exclusive = CreateFileW(path.wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(exclusive, INVALID_HANDLE_VALUE);
#else
  ASSERT_EQ(chmod(path.c_str(), 0), 0);
#endif

  azookey::host::SettingsStore store(path, std::chrono::milliseconds(20));
  const auto result = store.Load();

#ifdef _WIN32
  CloseHandle(exclusive);
#else
  ASSERT_EQ(chmod(path.c_str(), S_IRUSR | S_IWUSR), 0);
#endif

  EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_FALSE(result.quarantined_path.has_value());
  EXPECT_TRUE(std::filesystem::exists(path));
  EXPECT_FALSE(std::filesystem::exists(path.string() + ".invalid"));
}

TEST(SettingsStoreTest, LockTimeoutLeavesInvalidFileForLaterQuarantine) {
  ScopedTempDirectory temp("azookey_settings_lock_timeout");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, "{ invalid json");

  std::promise<bool> acquired;
  std::promise<void> release;
  auto release_future = release.get_future().share();
  std::thread holder([&] {
    auto lock =
        azookey::learning::AcquireExclusiveFileLockForPath(path, std::chrono::milliseconds(1000));
    acquired.set_value(lock.has_value());
    if (lock) release_future.wait();
  });
  const bool has_lock = acquired.get_future().get();
  if (!has_lock) {
    release.set_value();
    holder.join();
  }
  ASSERT_TRUE(has_lock);

  azookey::host::SettingsStore store(path, std::chrono::milliseconds(20));
  const auto blocked_result = store.Load();
  EXPECT_EQ(blocked_result.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_FALSE(blocked_result.quarantined_path.has_value());
  EXPECT_TRUE(std::filesystem::exists(path));

  release.set_value();
  holder.join();

  const auto retry_result = store.Load();
  EXPECT_EQ(retry_result.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_TRUE(retry_result.quarantined_path.has_value());
  EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(SettingsStoreTest, SharedLockSerializesAtomicWriterBeforeRead) {
  ScopedTempDirectory temp("azookey_settings_serialized_writer");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, "{ invalid json");

  using Clock = std::chrono::steady_clock;
  const auto elapsed_ms = [](Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
  };
  // Upper bounds that only keep a broken run from hanging; a passing run never
  // waits for them. The writer releases the lock as soon as its write returns.
  constexpr auto kHangGuard = std::chrono::seconds(30);

  std::promise<bool> acquired;
  std::promise<void> reader_ready;
  auto reader_ready_future = reader_ready.get_future().share();
  bool write_succeeded = false;
  bool saw_reader_ready = false;
  Clock::time_point locked_at;
  Clock::time_point written_at;
  std::thread writer([&] {
    auto lock = azookey::learning::AcquireExclusiveFileLockForPath(
        path, std::chrono::duration_cast<std::chrono::milliseconds>(kHangGuard));
    acquired.set_value(lock.has_value());
    if (!lock) return;
    locked_at = Clock::now();
    // Hold the lock until the reader is about to Load(), then give it a short
    // moment to reach the lock wait before the file changes.
    saw_reader_ready = reader_ready_future.wait_for(kHangGuard) == std::future_status::ready;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    write_succeeded = azookey::learning::WriteTextFileAtomically(
        path, R"({"liveConversion":true,"predictionEnabled":true})");
    written_at = Clock::now();
  });
  const bool has_lock = acquired.get_future().get();
  if (!has_lock) writer.join();
  ASSERT_TRUE(has_lock);

  // The reader's lock timeout is only a hang guard. If the shared lock did not
  // serialize the reader behind the writer, it would read the initial invalid
  // JSON and fail the Loaded assertion below.
  azookey::host::SettingsStore store(
      path, std::chrono::duration_cast<std::chrono::milliseconds>(kHangGuard));
  const auto load_started = Clock::now();
  reader_ready.set_value();
  const auto result = store.Load();
  const auto load_finished = Clock::now();
  writer.join();

  SCOPED_TRACE("result.error=" + result.error.value_or("<none>") +
               " write_succeeded=" + std::to_string(write_succeeded) +
               " saw_reader_ready=" + std::to_string(saw_reader_ready) +
               " load_ms=" + std::to_string(elapsed_ms(load_started, load_finished)) +
               " lock_held_ms=" + std::to_string(elapsed_ms(locked_at, written_at)) +
               " load_after_write_ms=" + std::to_string(elapsed_ms(written_at, load_finished)));
  EXPECT_TRUE(saw_reader_ready);
  EXPECT_TRUE(write_succeeded);
  EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_TRUE(result.settings.live_conversion);
  EXPECT_FALSE(result.quarantined_path.has_value());
  EXPECT_TRUE(std::filesystem::exists(path));
  EXPECT_FALSE(std::filesystem::exists(path.string() + ".invalid"));
}

TEST(SettingsStoreTest, InvalidReloadKeepsCurrentSettings) {
  ScopedTempDirectory temp("azookey_settings_reload_invalid");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"liveConversion":true,"logLevel":"debug",
                      "privacy":{"mode":"normal","redactLogs":false}})");

  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  ASSERT_TRUE(store.settings().live_conversion);
  ASSERT_EQ(store.settings().log_level, "debug");
  ASSERT_FALSE(store.settings().privacy_policy.secure);
  ASSERT_TRUE(store.settings().privacy_policy.detailed_logging_allowed);

  WriteText(path, "{ invalid json");
  const auto result = store.Reload();

  EXPECT_EQ(result.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_TRUE(result.settings.live_conversion);
  EXPECT_EQ(result.settings.log_level, "debug");
  EXPECT_TRUE(store.settings().live_conversion);
  EXPECT_EQ(store.settings().log_level, "debug");
  EXPECT_EQ(store.last_result().settings.log_level, "debug");
  EXPECT_TRUE(result.settings.privacy_policy.secure);
  EXPECT_FALSE(result.settings.privacy_policy.detailed_logging_allowed);
  EXPECT_TRUE(store.settings().privacy_policy.secure);
  EXPECT_FALSE(store.settings().privacy_policy.detailed_logging_allowed);
  EXPECT_TRUE(store.LockPrivacyPolicy().privacy_mode_secure);

  WriteText(path, R"({"privacy":{"mode":"normal","redactLogs":false}})");
  const auto restored = store.Reload();
  EXPECT_FALSE(restored.settings.privacy_policy.secure);
  EXPECT_FALSE(store.LockPrivacyPolicy().privacy_mode_secure);
  EXPECT_TRUE(restored.settings.privacy_policy.detailed_logging_allowed);
}

TEST(SettingsStoreTest, TypoAndAutoWordKeysReachTheEngineConfig) {
  ScopedTempDirectory temp("azookey_settings_typo_auto_word");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({
    "typoCorrectionMode": "auto_replace",
    "typoMinCount": 5,
    "autoWordRegistration": {
      "miningEnabled": false,
      "trendingEnabled": true,
      "registrationMode": "auto",
      "miningMinCount": 7,
      "trendingIntervalHours": 6
    }
  })");

  azookey::host::SettingsStore store(path);
  const auto result = store.Load();
  ASSERT_EQ(result.status, azookey::host::SettingsLoadStatus::Loaded);
  // typo-correction-learning-spec section 12.14 reads the v1 auto_replace as
  // aggressive, and the engine gets aggressive.
  EXPECT_EQ(store.settings().typo_correction.mode, "aggressive");
  EXPECT_EQ(store.settings().typo_min_count, 5);
  EXPECT_FALSE(store.settings().auto_word.mining_enabled);
  EXPECT_TRUE(store.settings().auto_word.trending_enabled);
  EXPECT_EQ(store.settings().auto_word.registration_mode, "auto");
  EXPECT_EQ(store.settings().auto_word.mining_min_count, 7);
  EXPECT_EQ(store.settings().auto_word.trending_interval_hours, 6);

  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      azookey::host::EngineConfig{}, store.settings());
  EXPECT_EQ(config.typo_correction_mode, "aggressive");
  EXPECT_EQ(config.typo_min_count, 5u);
  EXPECT_FALSE(config.auto_word_mining_enabled);
  EXPECT_TRUE(config.auto_word_trending_enabled);
  EXPECT_EQ(config.auto_word_trending_interval_hours, 6u);
  // registrationMode "auto" is what turns on automatic promotion.
  EXPECT_TRUE(config.auto_word_auto_register);
  EXPECT_EQ(config.auto_word_min_count, 7u);
}

TEST(SettingsStoreTest, TypoAndAutoWordDefaultsHoldAndInvalidValuesAreIgnored) {
  ScopedTempDirectory temp("azookey_settings_typo_auto_word_invalid");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({
    "typoCorrectionMode": "aggressive",
    "typoMinCount": 0,
    "autoWordRegistration": {
      "registrationMode": "whenever",
      "miningMinCount": 9999,
      "trendingIntervalHours": 8761
    }
  })");

  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  // An out-of-range or unknown value falls back to the documented default
  // rather than to an arbitrary one. A v2 mode in the v1 root key is not one.
  EXPECT_EQ(store.settings().typo_correction.mode, "suggest");
  EXPECT_EQ(store.settings().typo_min_count, 3);
  EXPECT_EQ(store.settings().auto_word.registration_mode, "confirm");
  EXPECT_EQ(store.settings().auto_word.mining_min_count, 3);

  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      azookey::host::EngineConfig{}, store.settings());
  // "confirm" is the safe default: nothing is registered without the user.
  EXPECT_FALSE(config.auto_word_auto_register);
  EXPECT_FALSE(config.auto_word_trending_enabled);
  EXPECT_EQ(config.auto_word_trending_interval_hours, 24u);
}

// typo-correction-learning-spec section 12.14: a valid typoCorrection.mode wins,
// otherwise the v1 root key is read in v2 terms, otherwise suggest. The engine
// gets the v2 mode, and enabled false is off whatever the mode.
TEST(SettingsStoreTest, TypoCorrectionModeMigratesFromTheV1RootKey) {
  ScopedTempDirectory temp("azookey_settings_typo_correction_migration");
  const auto path = temp.path() / "settings.json";
  struct Case {
    const char* json;
    const char* mode;
    const char* engine_mode;
  };
  for (const auto& item : {
           Case{"{}", "suggest", "suggest"},
           Case{R"({"typoCorrectionMode":"off"})", "off", "off"},
           Case{R"({"typoCorrectionMode":"auto_replace"})", "aggressive", "aggressive"},
           Case{R"({"typoCorrection":{"mode":"aggressive"}})", "aggressive", "aggressive"},
           Case{R"({"typoCorrection":{"mode":"rank"},"typoCorrectionMode":"auto_replace"})", "rank",
                "rank"},
           Case{R"({"typoCorrection":{"mode":"off"},"typoCorrectionMode":"auto_replace"})", "off",
                "off"},
           Case{R"({"typoCorrection":{"mode":"suggest"},"typoCorrectionMode":"off"})", "suggest",
                "suggest"},
           // An empty, unknown or mistyped v2 mode is unset, so the v1 key decides.
           Case{R"({"typoCorrection":{"mode":""},"typoCorrectionMode":"off"})", "off", "off"},
           Case{R"({"typoCorrection":{"mode":"auto_replace"},"typoCorrectionMode":"off"})", "off",
                "off"},
           Case{R"({"typoCorrection":{"mode":3},"typoCorrectionMode":"auto_replace"})",
                "aggressive", "aggressive"},
           Case{R"({"typoCorrection":{},"typoCorrectionMode":"auto_replace"})", "aggressive",
                "aggressive"},
           Case{R"({"typoCorrection":"aggressive","typoCorrectionMode":"off"})", "off", "off"},
           Case{R"({"typoCorrection":{"enabled":false,"mode":"aggressive"}})", "aggressive", "off"},
       }) {
    SCOPED_TRACE(item.json);
    WriteText(path, item.json);
    azookey::host::SettingsStore store(path);
    ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_EQ(store.settings().typo_correction.mode, item.mode);
    const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.settings());
    EXPECT_EQ(config.typo_correction_mode, item.engine_mode);
    // Off stops the learning too, through the same lock as the privacy policy.
    EXPECT_EQ(store.LockPrivacyPolicy().typo_learning, std::string(item.engine_mode) != "off");
    // The Host only reads: the file is left as it was.
    EXPECT_EQ(ReadText(path), item.json);
  }
}

// Section 12.14: each typoCorrection key falls back to its own default, an
// inverted confidence pair falls back as a pair, and disableInSecretApps cannot
// be turned off.
TEST(SettingsStoreTest, TypoCorrectionKeysFallBackOneByOne) {
  ScopedTempDirectory temp("azookey_settings_typo_correction_fields");
  const auto path = temp.path() / "settings.json";
  WriteText(path, R"({"typoCorrection":{"enabled":false,"learnPersonalPatterns":false,
    "keyboardLayout":"auto","maxReadingHypotheses":8,"minConfidenceForRanking":0.5,
    "minConfidenceForTopCandidate":0.8,"disableInSecretApps":false}})");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  auto typo = store.settings().typo_correction;
  EXPECT_FALSE(typo.enabled);
  EXPECT_FALSE(typo.learn_personal_patterns);
  EXPECT_FALSE(store.LockPrivacyPolicy().typo_learning);
  EXPECT_EQ(typo.max_reading_hypotheses, 8);
  EXPECT_DOUBLE_EQ(typo.min_confidence_for_ranking, 0.5);
  EXPECT_DOUBLE_EQ(typo.min_confidence_for_top_candidate, 0.8);
  EXPECT_TRUE(typo.disable_in_secret_apps);

  WriteText(path, R"({"typoCorrection":{"enabled":"no","learnPersonalPatterns":0,
    "keyboardLayout":"jis","maxReadingHypotheses":9,"minConfidenceForRanking":1.5,
    "minConfidenceForTopCandidate":0.95}})");
  ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  typo = store.settings().typo_correction;
  EXPECT_TRUE(typo.enabled);
  EXPECT_TRUE(typo.learn_personal_patterns);
  EXPECT_TRUE(store.LockPrivacyPolicy().typo_learning);
  EXPECT_EQ(typo.keyboard_layout, "auto");
  EXPECT_EQ(typo.max_reading_hypotheses, 3);
  // The out-of-range one alone falls back while the order still holds.
  EXPECT_DOUBLE_EQ(typo.min_confidence_for_ranking, 0.70);
  EXPECT_DOUBLE_EQ(typo.min_confidence_for_top_candidate, 0.95);

  for (
      const char* inverted : {
          R"({"typoCorrection":{"minConfidenceForRanking":0.95,"minConfidenceForTopCandidate":0.9}})",
          R"({"typoCorrection":{"minConfidenceForRanking":0.8,"minConfidenceForTopCandidate":0.8}})",
          R"({"typoCorrection":{"minConfidenceForRanking":0.95}})",
          R"({"typoCorrection":{"minConfidenceForTopCandidate":0.5}})",
      }) {
    SCOPED_TRACE(inverted);
    WriteText(path, inverted);
    ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_DOUBLE_EQ(store.settings().typo_correction.min_confidence_for_ranking, 0.70);
    EXPECT_DOUBLE_EQ(store.settings().typo_correction.min_confidence_for_top_candidate, 0.90);
  }
  for (const char* hypotheses : {"0", "2.5", "\"3\""}) {
    SCOPED_TRACE(hypotheses);
    WriteText(path,
              std::string(R"({"typoCorrection":{"maxReadingHypotheses":)") + hypotheses + "}}");
    ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_EQ(store.settings().typo_correction.max_reading_hypotheses, 3);
  }
}

// DEV-2399, sections 12.12 and 12.14: typoCorrection.recordAppName is off
// unless the file holds true, and the engine config carries it.
TEST(SettingsStoreTest, TypoRecordAppNameIsOffUnlessTrue) {
  ScopedTempDirectory temp("azookey_settings_typo_record_app_name");
  const auto path = temp.path() / "settings.json";
  struct Case {
    const char* json;
    bool expected;
  };
  for (const auto& item : {
           Case{"{}", false},
           Case{R"({"typoCorrection":{"recordAppName":true}})", true},
           Case{R"({"typoCorrection":{"recordAppName":false}})", false},
           Case{R"({"typoCorrection":{"recordAppName":"true"}})", false},
           Case{R"({"typoCorrection":{"recordAppName":1}})", false},
           // The recording itself stops with learnPersonalPatterns; the key is kept.
           Case{R"({"typoCorrection":{"recordAppName":true,"learnPersonalPatterns":false}})", true},
       }) {
    SCOPED_TRACE(item.json);
    WriteText(path, item.json);
    azookey::host::SettingsStore store(path);
    ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_EQ(store.settings().typo_correction.record_app_name, item.expected);
    const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.settings());
    EXPECT_EQ(config.typo_record_app_name, item.expected);
  }
}

TEST(SettingsStoreTest, OfflineModeSuppressesTrendingWithoutChangingRegistrationPreference) {
  ScopedTempDirectory temp("azookey_settings_offline_trending");
  const auto path = temp.path() / "settings.json";
  WriteText(path, R"({"privacy":{"mode":"offline"},"autoWordRegistration":{
    "trendingEnabled":true,"trendingIntervalHours":6,"registrationMode":"auto"}})");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_TRUE(store.settings().offline_mode);
  EXPECT_TRUE(store.settings().auto_word.trending_enabled);
  auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.settings());
  EXPECT_FALSE(config.auto_word_trending_enabled);
  EXPECT_EQ(config.auto_word_trending_interval_hours, 6u);
  EXPECT_TRUE(config.auto_word_auto_register);
  EXPECT_TRUE(config.auto_word_mining_enabled);

  // Private mode limits user-data transmission, not public dictionary downloads.
  for (const auto* privacy :
       {R"("privacy":{"mode":"normal"},)", R"("privacy":{"mode":"private"},)", ""}) {
    WriteText(path,
              std::string("{") + privacy + R"("autoWordRegistration":{"trendingEnabled":true}})");
    ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_FALSE(store.settings().offline_mode);
    EXPECT_TRUE(store.settings().auto_word.trending_enabled);
    config = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, store.settings());
    EXPECT_TRUE(config.auto_word_trending_enabled);
  }
}

TEST(SettingsStoreTest, TheShippedSampleMatchesTheParsedDefaults) {
  ScopedTempDirectory temp("azookey_settings_typo_auto_word_empty");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, "{}");

  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  // These are the values settings/default-settings.sample.json ships.
  EXPECT_FALSE(store.settings().inline_english_candidates);
  EXPECT_TRUE(store.settings().english.case_variants);
  EXPECT_FALSE(store.settings().english.full_width);
  EXPECT_EQ(store.settings().english.min_length, 2u);
  EXPECT_DOUBLE_EQ(store.settings().english.promote_threshold, 0.6);
  EXPECT_FALSE(store.settings().english.dictionary_enabled);
  EXPECT_EQ(store.settings().english.dictionary_path,
            "%LOCALAPPDATA%\\azooKey\\dict\\english-words.tsv");
  const auto& typo = store.settings().typo_correction;
  EXPECT_TRUE(typo.enabled);
  EXPECT_EQ(typo.mode, "suggest");
  EXPECT_TRUE(typo.learn_personal_patterns);
  EXPECT_EQ(typo.keyboard_layout, "auto");
  EXPECT_EQ(typo.max_reading_hypotheses, 3);
  EXPECT_DOUBLE_EQ(typo.min_confidence_for_ranking, 0.70);
  EXPECT_DOUBLE_EQ(typo.min_confidence_for_top_candidate, 0.90);
  EXPECT_TRUE(typo.disable_in_secret_apps);
  EXPECT_TRUE(store.LockPrivacyPolicy().typo_learning);
  EXPECT_EQ(store.settings().typo_min_count, 3);
  EXPECT_TRUE(store.settings().auto_word.mining_enabled);
  EXPECT_FALSE(store.settings().auto_word.trending_enabled);
  EXPECT_EQ(store.settings().auto_word.registration_mode, "confirm");
  EXPECT_EQ(store.settings().auto_word.mining_min_count, 3);
  EXPECT_EQ(store.settings().auto_word.trending_interval_hours, 24);
  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.settings());
  EXPECT_FALSE(config.auto_word_trending_enabled);
  EXPECT_EQ(config.auto_word_trending_interval_hours, 24u);
}

TEST(SettingsStoreTest, DictionaryLayerDefaultsIgnoreUnknownAndMistypedValues) {
  ScopedTempDirectory temp("azookey_settings_dictionary_defaults");
  const auto path = temp.path() / "settings.json";
  for (const auto* json :
       {"{}", R"({"dictionary":{}})", R"({"dictionary":false})", R"({"dictionary":null})",
        R"({"dictionary":[]})",
        R"({"dictionary":{"sudachiEnabled":"false","neologdEnabled":1,
                "namedEntityEnabled":null,"technicalTermsEnabled":{},
                "userDictionaryEnabled":[],"autoWordsEnabled":"true"}})",
        R"({"dictionary":{"unknown":false,"baseEnabled":false,"verifyOnLoad":true,
                "categoryBoosts":{"technical":1.2}}})"}) {
    SCOPED_TRACE(json);
    WriteText(path, json);
    azookey::host::SettingsStore store(path);
    ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
    const auto& dictionary = store.settings().dictionary;
    EXPECT_TRUE(dictionary.sudachi_enabled);
    EXPECT_FALSE(dictionary.neologd_enabled);
    EXPECT_TRUE(dictionary.named_entity_enabled);
    EXPECT_TRUE(dictionary.technical_terms_enabled);
    EXPECT_TRUE(dictionary.user_dictionary_enabled);
    EXPECT_TRUE(dictionary.auto_words_enabled);
  }
}

TEST(SettingsStoreTest, DictionaryLayerSwitchesParseApplyAndResetOnReload) {
  ScopedTempDirectory temp("azookey_settings_dictionary_reload");
  const auto path = temp.path() / "settings.json";
  WriteText(path, R"({"dictionary":{
    "sudachiEnabled":false,"neologdEnabled":true,"namedEntityEnabled":false,
    "technicalTermsEnabled":false,"userDictionaryEnabled":false,"autoWordsEnabled":false}})");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.settings());
  EXPECT_FALSE(config.dictionary.sudachi_enabled);
  EXPECT_TRUE(config.dictionary.neologd_enabled);
  EXPECT_FALSE(config.dictionary.named_entity_enabled);
  EXPECT_FALSE(config.dictionary.technical_terms_enabled);
  EXPECT_FALSE(config.dictionary.user_dictionary_enabled);
  EXPECT_FALSE(config.dictionary.auto_words_enabled);

  WriteText(path, "{}");
  ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  config = azookey::host::ApplyRuntimeSettingsToEngineConfig(config, store.settings());
  EXPECT_TRUE(config.dictionary.sudachi_enabled);
  EXPECT_FALSE(config.dictionary.neologd_enabled);
  EXPECT_TRUE(config.dictionary.named_entity_enabled);
  EXPECT_TRUE(config.dictionary.technical_terms_enabled);
  EXPECT_TRUE(config.dictionary.user_dictionary_enabled);
  EXPECT_TRUE(config.dictionary.auto_words_enabled);
}

// diagnostics-compat-spec section 12.2.1: a file an older settings app wrote still holds this key.
TEST(SettingsStoreTest, RetiredAppDictionaryKeyLeavesTheOtherSettingsInEffect) {
  ScopedTempDirectory temp("azookey_settings_dictionary_retired");
  const auto path = temp.path() / "settings.json";
  for (const char* stored : {"true", "false"}) {
    SCOPED_TRACE(stored);
    const std::string text = std::string(R"({"liveConversion":true,"dictionary":{
      "sudachiEnabled":false,"autoWordsEnabled":false,"appSpecificDictionaryEnabled":)") +
                             stored + "}}";
    WriteText(path, text);
    azookey::host::SettingsStore store(path);
    const auto loaded = store.Load();
    EXPECT_EQ(loaded.status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_FALSE(loaded.error);
    EXPECT_TRUE(store.settings().live_conversion);
    const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig({}, store.settings());
    EXPECT_FALSE(config.dictionary.sudachi_enabled);
    EXPECT_FALSE(config.dictionary.auto_words_enabled);
    EXPECT_TRUE(config.dictionary.user_dictionary_enabled);
    EXPECT_EQ(ReadText(path), text);
  }
}

TEST(SettingsStoreTest, PrivacyPublicationWaitsForActiveLearningGuard) {
  using namespace std::chrono_literals;
  ScopedTempDirectory temp("azookey_settings_privacy_publication");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"privacy":{"mode":"normal"}})");
  azookey::host::SettingsStore store(path);
  store.Load();
  auto guard = store.LockPrivacyPolicy();
  EXPECT_FALSE(guard.policy.secure);
  WriteText(path, R"({"privacy":{"mode":"secure"}})");
  std::promise<void> started;
  auto entered = started.get_future();
  auto reload = std::async(std::launch::async, [&] {
    started.set_value();
    return store.Reload();
  });
  entered.wait();
  EXPECT_EQ(reload.wait_for(100ms), std::future_status::timeout);
  EXPECT_FALSE(guard.policy.secure);
  guard.lock.unlock();
  const auto result = reload.get();
  EXPECT_TRUE(result.settings.privacy_policy.secure);
  EXPECT_TRUE(store.LockPrivacyPolicy().policy.secure);
  WriteText(path, R"({"privacy":{"mode":"normal"}})");
  store.Reload();
  EXPECT_FALSE(store.LockPrivacyPolicy().policy.secure);
  WriteText(path, "invalid json");
  store.Reload();
  EXPECT_TRUE(store.LockPrivacyPolicy().policy.secure);
}

// M47 section 8.5.3: SafeMode turns AI and learning off over whatever the rest
// of the file asks for, and the engine config follows.
TEST(SettingsStoreTest, SafeModeOverridesModelAiAndLearning) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_overrides");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  const std::string rest =
      R"("aiBackend":"openai","llmMagicConversion":true,"batchConversionMode":"ai-cleanup",)"
      R"("privacy":{"mode":"normal","redactLogs":false,"aiEnabled":true,"externalAiEnabled":true},)"
      R"("reranker":{"nllRerankEnabled":true},"typoCorrectionMode":"auto_replace",)"
      R"("typoCorrection":{"enabled":true,"mode":"aggressive","learnPersonalPatterns":true,)"
      R"("recordAppName":true},)"
      R"("autoWordRegistration":{"miningEnabled":true,"trendingEnabled":true},)"
      R"("model":{"enabled":true,"selectedPath":"C:/models/zenzai.gguf","autoLoadOnHostStart":true})";
  WriteText(path, "{" + rest + "}");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_FALSE(store.settings().safe_mode.enabled);
  EXPECT_TRUE(store.settings().model.enabled);
  EXPECT_FALSE(store.settings().privacy_policy.secure);

  WriteText(path, "{" + rest +
                      R"(,"safeMode":{"enabled":true,"enteredAt":"2026-09-22T01:02:03Z",)"
                      R"("lastCrashCount":3}})");
  ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto& settings = store.settings();
  EXPECT_TRUE(settings.safe_mode.enabled);
  EXPECT_EQ(settings.safe_mode.entered_at, "2026-09-22T01:02:03Z");
  EXPECT_EQ(settings.safe_mode.last_crash_count, 3);
  EXPECT_FALSE(settings.model.enabled);
  EXPECT_FALSE(settings.model.auto_load_on_host_start);
  EXPECT_FALSE(settings.nll.enabled);
  EXPECT_FALSE(settings.llm_magic_conversion);
  EXPECT_EQ(settings.ai_backend, "none");
  EXPECT_EQ(settings.batch_conversion_mode, "neural");
  EXPECT_FALSE(settings.ai_privacy.ai);
  EXPECT_FALSE(settings.ai_privacy.external);
  EXPECT_TRUE(settings.privacy_policy.secure);
  EXPECT_TRUE(store.LockPrivacyPolicy().policy.secure);
  // DEV-1829: learning stops, predictions do not.
  EXPECT_FALSE(settings.privacy_mode_secure);
  EXPECT_FALSE(store.LockPrivacyPolicy().privacy_mode_secure);
  // Over the migrated typoCorrection.mode, not only the v1 root key.
  EXPECT_FALSE(settings.typo_correction.enabled);
  EXPECT_EQ(settings.typo_correction.mode, "off");
  EXPECT_FALSE(settings.typo_correction.learn_personal_patterns);
  EXPECT_FALSE(settings.typo_correction.record_app_name);
  EXPECT_FALSE(store.LockPrivacyPolicy().typo_learning);
  EXPECT_FALSE(settings.auto_word.mining_enabled);
  EXPECT_FALSE(settings.auto_word.trending_enabled);

  azookey::host::EngineConfig base;
  base.model_path = "C:/models/zenzai.gguf";
  base.auto_word_trending_enabled = true;
  const auto config = azookey::host::ApplyRuntimeSettingsToEngineConfig(base, settings);
  EXPECT_TRUE(config.model_path.empty());
  EXPECT_FALSE(config.nll.enabled);
  EXPECT_FALSE(config.auto_word_mining_enabled);
  EXPECT_FALSE(config.auto_word_trending_enabled);
  EXPECT_EQ(config.typo_correction_mode, "off");
  EXPECT_FALSE(config.typo_record_app_name);
}

// DEV-2091: the Host's startup applies the same overrides to settings whose
// reload lost the SafeMode flag, so the engine config carries the SafeMode
// values (typo correction off, no mining) while the engine is in SafeMode.
TEST(SettingsStoreTest, ApplySafeModeOverridesMatchesTheFlaggedLoad) {
  ScopedTempDirectory temp("azookey_settings_apply_safe_mode_overrides");
  const auto path = temp.path() / "settings.json";
  const std::string rest =
      R"("aiBackend":"openai","llmMagicConversion":true,"batchConversionMode":"ai-cleanup",)"
      R"("privacy":{"mode":"normal","redactLogs":false,"aiEnabled":true,"externalAiEnabled":true},)"
      R"("reranker":{"nllRerankEnabled":true},"typoCorrectionMode":"auto_replace",)"
      R"("typoCorrection":{"enabled":true,"mode":"aggressive","learnPersonalPatterns":true,)"
      R"("recordAppName":true},)"
      R"("autoWordRegistration":{"miningEnabled":true,"trendingEnabled":true},)"
      R"("model":{"enabled":true,"selectedPath":"C:/models/zenzai.gguf","autoLoadOnHostStart":true})";
  WriteText(path, "{" + rest + "}");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  auto lost_flag = store.settings();
  ASSERT_FALSE(lost_flag.safe_mode.enabled);
  azookey::host::EngineConfig base;
  base.model_path = "C:/models/zenzai.gguf";
  const auto before = azookey::host::ApplyRuntimeSettingsToEngineConfig(base, lost_flag);
  ASSERT_NE(before.typo_correction_mode, "off");
  ASSERT_TRUE(before.auto_word_mining_enabled);
  ASSERT_TRUE(before.typo_record_app_name);

  azookey::host::ApplySafeModeOverrides(lost_flag);
  WriteText(path, "{" + rest + R"(,"safeMode":{"enabled":true}})");
  ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto& flagged = store.settings();
  ASSERT_TRUE(flagged.safe_mode.enabled);
  EXPECT_EQ(lost_flag.model.enabled, flagged.model.enabled);
  EXPECT_EQ(lost_flag.model.auto_load_on_host_start, flagged.model.auto_load_on_host_start);
  EXPECT_EQ(lost_flag.nll.enabled, flagged.nll.enabled);
  EXPECT_EQ(lost_flag.llm_magic_conversion, flagged.llm_magic_conversion);
  EXPECT_EQ(lost_flag.ai_backend, flagged.ai_backend);
  EXPECT_EQ(lost_flag.batch_conversion_mode, flagged.batch_conversion_mode);
  EXPECT_EQ(lost_flag.ai_privacy.ai, flagged.ai_privacy.ai);
  EXPECT_EQ(lost_flag.ai_privacy.external, flagged.ai_privacy.external);
  EXPECT_EQ(lost_flag.privacy_policy.secure, flagged.privacy_policy.secure);
  EXPECT_EQ(lost_flag.privacy_policy.learning_allowed, flagged.privacy_policy.learning_allowed);
  EXPECT_EQ(lost_flag.typo_correction.enabled, flagged.typo_correction.enabled);
  EXPECT_EQ(lost_flag.typo_correction.mode, flagged.typo_correction.mode);
  EXPECT_EQ(lost_flag.typo_correction.learn_personal_patterns,
            flagged.typo_correction.learn_personal_patterns);
  EXPECT_EQ(lost_flag.typo_correction.record_app_name, flagged.typo_correction.record_app_name);
  EXPECT_EQ(lost_flag.auto_word.mining_enabled, flagged.auto_word.mining_enabled);
  EXPECT_EQ(lost_flag.auto_word.trending_enabled, flagged.auto_word.trending_enabled);

  const auto after = azookey::host::ApplyRuntimeSettingsToEngineConfig(base, lost_flag);
  EXPECT_EQ(after.typo_correction_mode, "off");
  EXPECT_FALSE(after.typo_record_app_name);
  EXPECT_FALSE(after.auto_word_mining_enabled);
  EXPECT_FALSE(after.nll.enabled);
  EXPECT_TRUE(after.model_path.empty());
}

// DEV-2091: a power source change rebuilds the engine config from the held
// settings, which lack the SafeMode values when the startup reload lost the
// flag; the engine's SafeMode puts them back, and nothing else changes them.
TEST(SettingsStoreTest, SettingsForEngineConfigFollowsTheEngineSafeMode) {
  ScopedTempDirectory temp("azookey_settings_for_engine_config");
  const auto path = temp.path() / "settings.json";
  const std::string rest =
      R"("privacy":{"mode":"normal"},"reranker":{"nllRerankEnabled":true},)"
      R"("typoCorrection":{"enabled":true,"mode":"suggest","learnPersonalPatterns":true},)"
      R"("autoWordRegistration":{"miningEnabled":true},"powerProfile":"balanced",)"
      R"("model":{"enabled":true,"selectedPath":"C:/models/zenzai.gguf"})";
  WriteText(path, "{" + rest + "}");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto held = store.settings();
  azookey::host::EngineConfig base;
  base.model_path = "C:/models/zenzai.gguf";
  const auto config_of = [&](const azookey::host::RuntimeSettings& settings) {
    return azookey::host::ApplyRuntimeSettingsToEngineConfig(base, settings);
  };

  const auto healthy = config_of(azookey::host::SettingsForEngineConfig(held, false));
  EXPECT_EQ(healthy.typo_correction_mode, config_of(held).typo_correction_mode);
  ASSERT_NE(healthy.typo_correction_mode, "off");
  EXPECT_TRUE(healthy.auto_word_mining_enabled);
  EXPECT_FALSE(healthy.model_path.empty());

  const auto lost_flag = azookey::host::SettingsForEngineConfig(held, true);
  EXPECT_EQ(lost_flag.power_profile, held.power_profile);
  const auto safe = config_of(lost_flag);
  EXPECT_EQ(safe.typo_correction_mode, "off");
  EXPECT_FALSE(safe.auto_word_mining_enabled);
  EXPECT_FALSE(safe.nll.enabled);
  EXPECT_TRUE(safe.model_path.empty());

  WriteText(path, "{" + rest + R"(,"safeMode":{"enabled":true}})");
  ASSERT_EQ(store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto flagged = config_of(store.settings());
  const auto again = config_of(azookey::host::SettingsForEngineConfig(store.settings(), true));
  EXPECT_EQ(again.typo_correction_mode, flagged.typo_correction_mode);
  EXPECT_EQ(again.auto_word_mining_enabled, flagged.auto_word_mining_enabled);
  EXPECT_EQ(again.nll.enabled, flagged.nll.enabled);
  EXPECT_EQ(again.model_path, flagged.model_path);
}

TEST(SettingsStoreTest, SafeModeDefaultsOffAndIgnoresMistypedValues) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_defaults");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"safeMode":{"enabled":"yes","enteredAt":7,"lastCrashCount":-1}})");
  azookey::host::SettingsStore store(path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_FALSE(store.settings().safe_mode.enabled);
  EXPECT_TRUE(store.settings().safe_mode.entered_at.empty());
  EXPECT_EQ(store.settings().safe_mode.last_crash_count, 0);
  EXPECT_TRUE(store.settings().model.enabled);
}

TEST(SettingsStoreTest, PersistSafeModeKeepsOtherKeysAndLoadsBackEnabled) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_persist");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, R"({"maxCandidates":5,"model":{"selectedPath":"a.gguf"},"unknownKey":[1,2]})");
  azookey::host::SettingsStore store(path);
  ASSERT_TRUE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 3));
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_TRUE(store.settings().safe_mode.enabled);
  EXPECT_EQ(store.settings().safe_mode.entered_at, "2026-09-22T01:02:03Z");
  EXPECT_EQ(store.settings().safe_mode.last_crash_count, 3);
  EXPECT_EQ(store.settings().max_candidates, 5);
  EXPECT_EQ(store.settings().model.selected_path, "a.gguf");

  EXPECT_NE(ReadText(path).find(R"("unknownKey":[1,2])"), std::string::npos) << ReadText(path);
}

TEST(SettingsStoreTest, PersistSafeModeCreatesAMissingFile) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_missing");
  const auto& dir = temp.path();
  const auto path = dir / "config" / "settings.json";
  std::filesystem::create_directories(path.parent_path());
  azookey::host::SettingsStore store(path);
  ASSERT_TRUE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 4));
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  EXPECT_TRUE(store.settings().safe_mode.enabled);
  EXPECT_EQ(store.settings().safe_mode.last_crash_count, 4);
}

TEST(SettingsStoreTest, PersistSafeModeLeavesAnUnparsableFileAlone) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_invalid");
  const auto& dir = temp.path();
  const auto path = dir / "settings.json";
  WriteText(path, "{ not json");
  azookey::host::SettingsStore store(path);
  EXPECT_FALSE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 3));
  EXPECT_EQ(ReadText(path), "{ not json");
}

// DEV-2165: the reload right after the startup entry. A writer outside the file
// lock that replaced the file in between drops the flag, with no safeMode or
// with an older entry's record; the Host writes it once more with the same
// values, keeping that writer's keys.
TEST(SettingsStoreTest, SafeModeFlagLostToAnOutsideWriterIsWrittenAgain) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_flag_lost");
  const auto path = temp.path() / "settings.json";
  WriteText(path, R"({"maxCandidates":5})");
  azookey::host::SettingsStore store(path);
  const std::string entered_at = "2026-09-22T01:02:03Z";
  for (const char* replaced :
       {R"({"maxCandidates":7})",
        R"({"maxCandidates":7,"safeMode":{"enabled":false,"enteredAt":"2026-09-01T00:00:00Z"}})"}) {
    ASSERT_TRUE(store.PersistSafeModeEntered(entered_at, 3));
    WriteText(path, replaced);
    const auto reloaded = store.Load();
    ASSERT_EQ(reloaded.status, azookey::host::SettingsLoadStatus::Loaded);
    EXPECT_TRUE(azookey::host::SafeModeFlagLostAfterEntry(reloaded, entered_at)) << replaced;

    ASSERT_TRUE(store.PersistSafeModeEntered(entered_at, 3));
    const auto again = store.Load();
    EXPECT_TRUE(again.settings.safe_mode.enabled);
    EXPECT_EQ(again.settings.safe_mode.entered_at, entered_at);
    EXPECT_EQ(again.settings.max_candidates, 7);
    EXPECT_FALSE(azookey::host::SafeModeFlagLostAfterEntry(again, entered_at));
  }
}

// The settings app turns the flag off only on the entry it read, so an
// unchanged enteredAt is the user's clear, which the Host leaves off.
TEST(SettingsStoreTest, SafeModeClearedOnTheSameEntryIsNotALostFlag) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_cleared_entry");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  ASSERT_TRUE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 3));
  WriteText(
      path,
      R"({"safeMode":{"enabled":false,"enteredAt":"2026-09-22T01:02:03Z","lastCrashCount":3}})");
  const auto reloaded = store.Load();
  ASSERT_EQ(reloaded.status, azookey::host::SettingsLoadStatus::Loaded);
  ASSERT_FALSE(reloaded.settings.safe_mode.enabled);
  EXPECT_FALSE(azookey::host::SafeModeFlagLostAfterEntry(reloaded, "2026-09-22T01:02:03Z"));
}

// A file that cannot be read after the entry is not written over, for the
// reason the entry itself leaves it alone; a file that is gone is written
// again, as the entry itself creates a missing file (section 8.5.3).
TEST(SettingsStoreTest, SafeModeFlagIsNotRewrittenOverAnUnreadableFile) {
  ScopedTempDirectory temp("azookey_settings_safe_mode_flag_unreadable");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  ASSERT_TRUE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 3));
  WriteText(path, "{ not json");
  const auto reloaded = store.Load();
  ASSERT_EQ(reloaded.status, azookey::host::SettingsLoadStatus::Invalid);
  EXPECT_FALSE(azookey::host::SafeModeFlagLostAfterEntry(reloaded, "2026-09-22T01:02:03Z"));

  ASSERT_TRUE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 3));
  std::filesystem::remove(path);
  const auto missing = store.Load();
  ASSERT_EQ(missing.status, azookey::host::SettingsLoadStatus::Missing);
  EXPECT_TRUE(azookey::host::SafeModeFlagLostAfterEntry(missing, "2026-09-22T01:02:03Z"));
  ASSERT_TRUE(store.PersistSafeModeEntered("2026-09-22T01:02:03Z", 3));
  EXPECT_TRUE(store.Load().settings.safe_mode.enabled);
}

TEST(SettingsStoreTest, BenchmarkHistoryRetainsSevenResultsAndLatestDiskSettings) {
  ScopedTempDirectory temp("azookey_benchmark_history");
  const auto settings_path = temp.path() / "settings.json";
  const auto model_path = azookey::core::PathToUtf8(temp.path() / "model.gguf");
  WriteText(settings_path, R"({"maxCandidates":5,"model":{"selectedPath":"old.gguf"}})");
  azookey::host::SettingsStore store(settings_path);
  ASSERT_EQ(store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  // A different writer changed the file after Load; never merge into the snapshot.
  WriteText(settings_path, R"({"maxCandidates":9,"safeMode":{"enabled":true},
      "unknownRoot":[1],"model":{"selectedPath":"new.gguf","unknownModel":true,
      "benchmarkHistory":[{"model":"legacy","status":"success"},false]}})");
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.p50_ms = 1;
  response.p95_ms = 2;
  response.p99_ms = 3;
  response.load_ms = 4;
  response.rss_mb = 5;
  response.vram_mb = 6;
  for (uint32_t i = 0; i < 9; ++i) {
    response.status = i % 3 == 0 ? "success" : i % 3 == 1 ? "timeout" : "error";
    response.error =
        response.status == "error" ? std::optional<std::string>{"load_failed"} : std::nullopt;
    response.iterations_completed = i;
    ASSERT_TRUE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
  }
  const auto document = azookey::ipc::json::Parse(ReadText(settings_path));
  ASSERT_TRUE(document);
  EXPECT_EQ(document->GetInt("maxCandidates"), 9);
  EXPECT_TRUE(document->Find("unknownRoot"));
  ASSERT_TRUE(document->FindObject("safeMode"));
  EXPECT_TRUE(document->FindObject("safeMode")->at("enabled").AsBool());
  const auto* model = document->Find("model");
  ASSERT_TRUE(model);
  EXPECT_EQ(model->GetString("selectedPath"), "new.gguf");
  EXPECT_EQ(model->GetBool("unknownModel"), true);
  const auto* history = model->GetArray("benchmarkHistory");
  ASSERT_TRUE(history);
  ASSERT_EQ(history->size(), 7u);
  for (size_t i = 0; i < history->size(); ++i) {
    EXPECT_EQ((*history)[i].GetUInt("iterations_completed"), i + 2);
    EXPECT_EQ((*history)[i].GetString("path"), model_path);
    EXPECT_EQ((*history)[i].GetString("completedAt"), "2026-10-10T10:00:00Z");
  }
  const auto& last = history->back();
  EXPECT_EQ(last.GetString("status"), "error");
  EXPECT_EQ(last.GetString("error"), "load_failed");
  EXPECT_EQ(last.GetNumber("p50_ms"), 1);
  EXPECT_EQ(last.GetNumber("p95_ms"), 2);
  EXPECT_EQ(last.GetNumber("p99_ms"), 3);
  EXPECT_EQ(last.GetNumber("load_ms"), 4);
  EXPECT_EQ(last.GetNumber("rss_mb"), 5);
  EXPECT_EQ(last.GetNumber("vram_mb"), 6);
  EXPECT_EQ(store.settings().max_candidates, 5);  // No runtime reload.
}

TEST(SettingsStoreTest, BenchmarkHistoryCreatesMissingFileAndPreservesNullMetrics) {
  ScopedTempDirectory temp("azookey_benchmark_missing");
  const auto path = temp.path() / "config" / "settings.json";
  azookey::host::SettingsStore store(path);
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.status = "success";
  ASSERT_TRUE(store.PersistBenchmarkResult(azookey::core::PathToUtf8(temp.path() / "model.gguf"),
                                           "2026-10-10T10:00:00Z", response));
  const auto document = azookey::ipc::json::Parse(ReadText(path));
  ASSERT_TRUE(document && document->Find("model"));
  const auto* history = document->Find("model")->GetArray("benchmarkHistory");
  ASSERT_TRUE(history);
  ASSERT_EQ(history->size(), 1u);
  EXPECT_TRUE(history->front().Find("vram_mb")->IsNull());
  EXPECT_TRUE(history->front().Find("error")->IsNull());
}

TEST(SettingsStoreTest, BenchmarkHistoryLeavesUnreadableAndInvalidDocumentsAlone) {
  ScopedTempDirectory temp("azookey_benchmark_invalid");
  const auto path = temp.path() / "settings.json";
  const auto model_path = azookey::core::PathToUtf8(temp.path() / "model.gguf");
  azookey::host::SettingsStore store(path);
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.status = "success";
  for (const auto* text : {"{ not json", "[]", R"({"model":false})"}) {
    WriteText(path, text);
    EXPECT_FALSE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
    EXPECT_EQ(ReadText(path), text);
    EXPECT_FALSE(std::filesystem::exists(path.string() + ".invalid"));
  }
  std::filesystem::remove(path);
  std::filesystem::create_directory(path);
  EXPECT_FALSE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
  EXPECT_TRUE(std::filesystem::is_directory(path));
}

TEST(SettingsStoreTest, BenchmarkHistoryRejectsInvalidNewEntriesWithoutWriting) {
  ScopedTempDirectory temp("azookey_benchmark_entry_invalid");
  const auto path = temp.path() / "settings.json";
  const auto model_path = azookey::core::PathToUtf8(temp.path() / "model.gguf");
  WriteText(path, "{}");
  azookey::host::SettingsStore store(path);
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.status = "success";
  EXPECT_FALSE(store.PersistBenchmarkResult("relative.gguf", "2026-10-10T10:00:00Z", response));
  for (const auto* timestamp :
       {"0000-10-10T10:00:00Z", "2026-02-29T10:00:00Z", "2026-02-30T10:00:00Z",
        "2026-10-10T24:00:00Z", "2026-10-10T10:60:00Z", "2026-10-10T10:00:60Z",
        "2026-10-10T10:00:00+00:00"}) {
    EXPECT_FALSE(store.PersistBenchmarkResult(model_path, timestamp, response)) << timestamp;
  }
  response.p50_ms = -1;
  EXPECT_FALSE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
  response.p50_ms = 0;
  response.status = "unknown";
  EXPECT_FALSE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
  EXPECT_EQ(ReadText(path), "{}");
  response.status = "success";
  EXPECT_TRUE(store.PersistBenchmarkResult(model_path, "2024-02-29T23:59:59Z", response));
}

TEST(SettingsStoreTest, BenchmarkHistoryExcludesAdmissionRejectionsButRecordsExecutedErrors) {
  ScopedTempDirectory temp("azookey_benchmark_admission");
  const auto path = temp.path() / "settings.json";
  const auto model_path = azookey::core::PathToUtf8(temp.path() / "model.gguf");
  azookey::host::SettingsStore store(path);
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  for (const auto* error : {"invalid_request", "unsupported_backend", "invalid_model", "busy"}) {
    response.error = error;
    EXPECT_FALSE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
    EXPECT_FALSE(std::filesystem::exists(path));
  }
  for (const auto* error : {"load_failed", "benchmark_failed"}) {
    response.error = error;
    ASSERT_TRUE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
  }
  const auto original = ReadText(path);
  for (const auto* error : {"invalid_request", "unsupported_backend", "invalid_model", "busy"}) {
    response.error = error;
    EXPECT_FALSE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
    EXPECT_EQ(ReadText(path), original);
  }
  const auto document = azookey::ipc::json::Parse(original);
  ASSERT_TRUE(document && document->Find("model"));
  const auto* history = document->Find("model")->GetArray("benchmarkHistory");
  ASSERT_TRUE(history);
  ASSERT_EQ(history->size(), 2u);
  EXPECT_EQ(history->front().GetString("error"), "load_failed");
  EXPECT_EQ(history->back().GetString("error"), "benchmark_failed");
}

TEST(SettingsStoreTest, BenchmarkHistoryLockTimeoutLeavesOriginalFileAlone) {
  ScopedTempDirectory temp("azookey_benchmark_locked");
  const auto path = temp.path() / "settings.json";
  WriteText(path, "{}");
  std::promise<bool> acquired;
  std::promise<void> release;
  auto released = release.get_future();
  std::thread holder([&] {
    const auto lock = azookey::learning::AcquireExclusiveFileLockForPath(path);
    acquired.set_value(lock.has_value());
    released.wait();
  });
  const bool locked = acquired.get_future().get();
  azookey::host::SettingsStore store(path, std::chrono::milliseconds(0));
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.status = "success";
  const bool saved = store.PersistBenchmarkResult(azookey::core::PathToUtf8(temp.path() / "model"),
                                                  "2026-10-10T10:00:00Z", response);
  release.set_value();
  holder.join();
  ASSERT_TRUE(locked);
  EXPECT_FALSE(saved);
  EXPECT_EQ(ReadText(path), "{}");
}

TEST(SettingsStoreTest, BenchmarkHistoryConcurrentWritersRetainBothResults) {
  ScopedTempDirectory temp("azookey_benchmark_concurrent");
  const auto path = temp.path() / "settings.json";
  const auto model_path = azookey::core::PathToUtf8(temp.path() / "model.gguf");
  azookey::host::SettingsStore first(path);
  azookey::host::SettingsStore second(path);
  std::promise<void> start;
  const auto ready = start.get_future().share();
  const auto write = [&](azookey::host::SettingsStore& store, const char* backend) {
    ready.wait();
    azookey::ipc::BenchmarkModelResponse response;
    response.backend = backend;
    response.status = "success";
    return store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response);
  };
  auto a = std::async(std::launch::async, [&] { return write(first, "cpu"); });
  auto b = std::async(std::launch::async, [&] { return write(second, "vulkan"); });
  start.set_value();
  EXPECT_TRUE(a.get());
  EXPECT_TRUE(b.get());
  const auto document = azookey::ipc::json::Parse(ReadText(path));
  ASSERT_TRUE(document && document->Find("model"));
  const auto* history = document->Find("model")->GetArray("benchmarkHistory");
  ASSERT_TRUE(history);
  ASSERT_EQ(history->size(), 2u);
  EXPECT_NE(history->front().GetString("backend"), history->back().GetString("backend"));
}

TEST(SettingsStoreTest, BenchmarkHistoryDropsMalformedCanonicalRowsOnAppend) {
  ScopedTempDirectory temp("azookey_benchmark_bad_rows");
  const auto path = temp.path() / "settings.json";
  const auto model_path = azookey::core::PathToUtf8(temp.path() / "model.gguf");
  azookey::host::SettingsStore store(path);
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.status = "success";
  ASSERT_TRUE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:00:00Z", response));
  const auto parsed = azookey::ipc::json::Parse(ReadText(path));
  ASSERT_TRUE(parsed && parsed->Find("model"));
  const auto* history = parsed->Find("model")->GetArray("benchmarkHistory");
  ASSERT_TRUE(history && !history->empty());
  const auto canonical = history->front().AsObject();
  azookey::ipc::json::Array rows{azookey::ipc::json::Value(canonical)};
  for (const auto& [key, value] : azookey::ipc::json::Object{{"completedAt", "not-a-date"},
                                                             {"status", "unknown"},
                                                             {"p95_ms", -1},
                                                             {"vram_mb", "invalid"},
                                                             {"iterations_completed", 1.5},
                                                             {"error", false},
                                                             {"extra", true}}) {
    auto malformed = canonical;
    malformed[key] = value;
    rows.emplace_back(std::move(malformed));
  }
  auto missing = canonical;
  missing.erase("load_ms");
  rows.emplace_back(std::move(missing));
  auto model = parsed->Find("model")->AsObject();
  model["benchmarkHistory"] = azookey::ipc::json::Value(std::move(rows));
  auto root = parsed->AsObject();
  root["model"] = azookey::ipc::json::Value(std::move(model));
  WriteText(path, azookey::ipc::json::Stringify(azookey::ipc::json::Value(std::move(root))));
  ASSERT_TRUE(store.PersistBenchmarkResult(model_path, "2026-10-10T10:01:00Z", response));
  const auto saved = azookey::ipc::json::Parse(ReadText(path));
  ASSERT_TRUE(saved && saved->Find("model"));
  const auto* kept = saved->Find("model")->GetArray("benchmarkHistory");
  ASSERT_TRUE(kept);
  ASSERT_EQ(kept->size(), 2u);
  EXPECT_EQ(kept->front().GetString("completedAt"), "2026-10-10T10:00:00Z");
  EXPECT_EQ(kept->back().GetString("completedAt"), "2026-10-10T10:01:00Z");
}

#ifdef _WIN32
TEST(SettingsStoreTest, BenchmarkHistoryReplacementFailurePreservesOriginal) {
  ScopedTempDirectory temp("azookey_benchmark_replace_failure");
  const auto path = temp.path() / "settings.json";
  WriteText(path, "{}");
  // Reads remain possible, but replacement needs FILE_SHARE_DELETE.
  const HANDLE held = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(held, INVALID_HANDLE_VALUE);
  azookey::host::SettingsStore store(path);
  azookey::ipc::BenchmarkModelResponse response;
  response.backend = "cpu";
  response.status = "success";
  const bool saved = store.PersistBenchmarkResult(azookey::core::PathToUtf8(temp.path() / "model"),
                                                  "2026-10-10T10:00:00Z", response);
  CloseHandle(held);
  EXPECT_FALSE(saved);
  EXPECT_EQ(ReadText(path), "{}");
  for (const auto& file : std::filesystem::directory_iterator(temp.path())) {
    EXPECT_EQ(file.path(), path);  // No orphaned atomic-write temporary file.
  }
}
#endif

// M73 (docs/homophone-notes-spec.md section 6): off by default, follows each
// load, and reads a value other than a boolean as the default.
TEST(SettingsStoreTest, HomophoneNotesDefaultsOffAndFollowsEachLoad) {
  ScopedTempDirectory temp("azookey_settings_homophone_notes");
  const auto path = temp.path() / "settings.json";
  azookey::host::SettingsStore store(path);
  EXPECT_FALSE(store.Load().settings.homophone_notes);  // No file.
  EXPECT_FALSE(store.homophone_notes_enabled());
  WriteText(path, R"({"homophoneNotes": true})");
  EXPECT_TRUE(store.Reload().settings.homophone_notes);
  EXPECT_TRUE(store.homophone_notes_enabled());
  WriteText(path, R"({"homophoneNotes": "true"})");
  EXPECT_FALSE(store.Reload().settings.homophone_notes);
  EXPECT_FALSE(store.homophone_notes_enabled());
  WriteText(path, R"({"homophoneNotes": true})");
  ASSERT_TRUE(store.Reload().settings.homophone_notes);
  WriteText(path, R"({})");
  EXPECT_FALSE(store.Reload().settings.homophone_notes);
  EXPECT_FALSE(store.homophone_notes_enabled());
}
