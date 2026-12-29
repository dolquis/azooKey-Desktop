#include "SettingsDocument.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#include "azookey/core/AppProfileResolver.h"
#include "azookey/ipc/Json.h"
#include "azookey/learning/AtomicFile.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/FileLock.h"

namespace azookey::settings {
namespace {

namespace j = azookey::ipc::json;

bool IsStringEnum(const j::Value& value, std::initializer_list<std::string_view> allowed) {
  if (!value.IsString()) return false;
  for (const auto candidate : allowed) {
    if (value.AsString() == candidate) return true;
  }
  return false;
}

bool IsInteger(const j::Value& value, std::optional<double> minimum = std::nullopt,
               std::optional<double> maximum = std::nullopt) {
  if (!value.IsNumber() || !std::isfinite(value.AsNumber()) ||
      std::floor(value.AsNumber()) != value.AsNumber()) {
    return false;
  }
  return (!minimum || value.AsNumber() >= *minimum) && (!maximum || value.AsNumber() <= *maximum);
}

j::Object SanitizeModel(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "enabled" || key == "autoLoadOnHostStart" || key == "fallbackToSimpleConverter" ||
        key == "benchmarkOnModelChange") {
      valid = value.IsBool();
    } else if (key == "selectedPath") {
      valid = value.IsString();
    } else if (key == "backendPreference") {
      valid = IsStringEnum(value, {"auto", "cpu", "cuda", "vulkan", "winml", "directml", "npu"});
    } else if (key == "epPreference") {
      valid = IsStringEnum(value, {"auto", "npu", "gpu", "cpu"});
    } else if (key == "nGpuLayers") {
      valid = IsInteger(value);
    } else if (key == "benchmarkHistory") {
      valid = value.IsArray();
    }

    if (valid) {
      output.emplace(key, value);
    } else {
      warnings->push_back("model." + key + " was removed because it is unknown or invalid");
    }
  }
  return output;
}

j::Object SanitizeReranker(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "nllRerankEnabled" || key == "tinyNeuralEnabled" || key == "exposureTraceEnabled")
      valid = value.IsBool();
    else if (key == "tinyNeuralModelPath")
      valid = value.IsString();
    else if ((key == "tinyNeuralTimeoutMs" || key == "tinyNeuralFailureThreshold") &&
             IsInteger(value)) {
      const bool timeout = key == "tinyNeuralTimeoutMs";
      output.emplace(
          key, j::Value(std::clamp(value.AsNumber(), timeout ? 10.0 : 1.0, timeout ? 20.0 : 10.0)));
      continue;
    } else if (key == "nllTopK")
      valid = IsInteger(value, 1, 16);
    else if (key == "nllBudgetMs")
      valid = IsInteger(value, 5, 60);
    else if (key == "nllFailureThreshold")
      valid = IsInteger(value, 1, 10);
    else if (key == "nllWeight")
      valid = value.IsNumber() && std::isfinite(value.AsNumber()) && value.AsNumber() >= 0 &&
              value.AsNumber() <= 1;
    if (valid)
      output.emplace(key, value);
    else
      warnings->push_back("reranker." + key + " was removed because it is unknown or invalid");
  }
  return output;
}

j::Object SanitizeAutoUpdate(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "enabled") {
      valid = value.IsBool();
    } else if (key == "channel") {
      valid = IsStringEnum(value, {"stable", "beta"});
    } else if (key == "checkIntervalHours") {
      valid = IsInteger(value, 1.0);
    }
    if (valid) {
      output.emplace(key, value);
    } else {
      warnings->push_back("autoUpdate." + key + " was removed because it is unknown or invalid");
    }
  }
  return output;
}

// M47 safeMode, written by the Host on a crash loop. Dropping it here would let
// any unrelated save take the Host out of SafeMode.
j::Object SanitizeSafeMode(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "enabled") {
      valid = value.IsBool();
    } else if (key == "enteredAt") {
      valid = value.IsString();
    } else if (key == "lastCrashCount") {
      valid = IsInteger(value, 0.0);
    }
    if (valid) {
      output.emplace(key, value);
    } else {
      warnings->push_back("safeMode." + key + " was removed because it is unknown or invalid");
    }
  }
  return output;
}

j::Object SanitizeDictionary(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    // Retired, and written by older versions (docs/diagnostics-compat-spec.md section 12.2.1).
    if (key == "appSpecificDictionaryEnabled" && value.IsBool()) continue;
    const bool known = key == "sudachiEnabled" || key == "neologdEnabled" ||
                       key == "namedEntityEnabled" || key == "technicalTermsEnabled" ||
                       key == "userDictionaryEnabled" || key == "autoWordsEnabled";
    if (known && value.IsBool()) {
      output.emplace(key, value);
    } else {
      warnings->push_back("dictionary." + key + " was removed because it is unknown or invalid");
    }
  }
  return output;
}

j::Object SanitizeAutoWordRegistration(const j::Object& input,
                                       std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "miningEnabled" || key == "trendingEnabled") {
      valid = value.IsBool();
    } else if (key == "registrationMode") {
      valid = IsStringEnum(value, {"confirm", "auto"});
    } else if (key == "miningMinCount") {
      valid = IsInteger(value, 1.0, 100.0);
    } else if (key == "trendingIntervalHours") {
      valid = IsInteger(value, 1.0, 8760.0);
    }
    if (valid) {
      output.emplace(key, value);
    } else {
      warnings->push_back("autoWordRegistration." + key +
                          " was removed because it is unknown or invalid");
    }
  }
  return output;
}

// typo-correction-learning-spec section 12.14, as the Host reads it: an invalid
// key goes alone, confidences out of order go as a pair (the defaults keep the
// order), and disableInSecretApps can only be true.
j::Object SanitizeTypoCorrection(const j::Object& input, std::vector<std::string>* warnings) {
  const auto is_unit = [](const j::Value& value) {
    return value.IsNumber() && std::isfinite(value.AsNumber()) && value.AsNumber() >= 0 &&
           value.AsNumber() <= 1;
  };
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "enabled" || key == "learnPersonalPatterns" || key == "recordAppName")
      valid = value.IsBool();
    else if (key == "mode")
      valid = IsStringEnum(value, {"off", "suggest", "rank", "aggressive"});
    else if (key == "keyboardLayout")
      valid = IsStringEnum(value, {"auto"});
    else if (key == "maxReadingHypotheses")
      valid = IsInteger(value, 1, 8);
    else if (key == "minConfidenceForRanking" || key == "minConfidenceForTopCandidate")
      valid = is_unit(value);
    else if (key == "disableInSecretApps")
      valid = value.IsBool() && value.AsBool();
    if (valid)
      output.emplace(key, value);
    else
      warnings->push_back("typoCorrection." + key +
                          " was removed because it is unknown or invalid");
  }
  const auto confidence = [&output](const char* key, double fallback) {
    const auto it = output.find(key);
    return it == output.end() ? fallback : it->second.AsNumber();
  };
  if (!(confidence("minConfidenceForRanking", 0.70) <
        confidence("minConfidenceForTopCandidate", 0.90))) {
    for (const char* key : {"minConfidenceForRanking", "minConfidenceForTopCandidate"}) {
      if (output.erase(key) != 0)
        warnings->push_back(std::string("typoCorrection.") + key +
                            " was removed because the confidences are out of order");
    }
  }
  return output;
}

j::Object SanitizeStringMap(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    if (value.IsString()) {
      output.emplace(key, value);
    } else {
      warnings->push_back("promptPrefixByApp." + key + " was removed because it is invalid");
    }
  }
  return output;
}

j::Object SanitizeRoot(const j::Object& input, std::vector<std::string>* warnings) {
  j::Object output;
  for (const auto& [key, value] : input) {
    bool valid = false;
    if (key == "inputMode") {
      valid = IsStringEnum(value, {"hiragana", "alnum_half", "alnum_full"});
    } else if (key == "convertKeysAction") {
      valid = IsStringEnum(value, {"default", "imeOnOff"});
    } else if (key == "liveConversion" || key == "fullWidthSpace" || key == "dynamicPunctuation" ||
               key == "inputScopeSwitching" || key == "llmMagicConversion" ||
               key == "predictionEnabled" || key == "includeContextInAITransform" ||
               key == "contextReselection" || key == "postCommitLint" ||
               key == "retroactiveRecompute" || key == "sentenceCompletion" ||
               key == "batchRomajiConversion" || key == "batchAutoPunctuation" ||
               key == "numberRewriter" || key == "katakanaRewriter" || key == "dateTimeRewriter" ||
               key == "calculatorRewriter" || key == "symbolRewriter" ||
               key == "inlineEnglishCandidates" || key == "mixedEnglishAutoConversion" ||
               key == "inlineEnglishCaseVariants" || key == "fullWidthEnglishCandidate" ||
               key == "inlineEnglishDictionary" || key == "emojiRewriter" ||
               key == "emojiTriggerSearch" || key == "homophoneNotes" || key == "bracketPairing" ||
               key == "bracketSkipOverClosing" || key == "bracketBackspaceDeletesPair" ||
               key == "bracketPairingInAlnumMode" || key == "bracketSymmetricQuotePairing" ||
               key == "bracketWrapSelection") {
      valid = value.IsBool();
    } else if (key == "bracketPairingTrigger") {
      valid = IsStringEnum(value, {"immediate", "composition"});
    } else if (key == "bracketPairingAppPolicy") {
      valid = IsStringEnum(value, {"denylist", "allowlist"});
    } else if (key == "bracketPairingApps") {
      valid = value.IsArray() && std::all_of(value.AsArray().begin(), value.AsArray().end(),
                                             [](const auto& item) { return item.IsString(); });
    } else if (key == "logLevel") {
      valid = IsStringEnum(value, {"error", "warn", "info", "debug"});
    } else if (key == "inputStyle") {
      valid = IsStringEnum(value, {"default", "azik", "kanaJis", "kanaUs", "custom"});
    } else if (key == "customRomajiTablePath" || key == "openAiApiKey" ||
               key == "openAiApiEndpoint" || key == "openAiModel" || key == "bracketPairsPath" ||
               key == "symbolDataPath" || key == "emojiDataPath" || key == "punctuationRulesPath" ||
               key == "inlineEnglishDictionaryPath") {
      valid = value.IsString();
    } else if (key == "punctuationConversion") {
      valid = IsStringEnum(value, {"off", "commit"});
    } else if (key == "dynamicPunctuationStyle") {
      valid = IsStringEnum(value, {"ja", "fullwidth_latin"});
    } else if (key == "dynamicPunctuationStability") {
      valid = IsStringEnum(value, {"onPause", "eager"});
    } else if (key == "dynamicPunctuationIdleMs") {
      valid = IsInteger(value, 1.0, 2147483647.0);
    } else if (key == "inlineEnglishMinLength") {
      valid = IsInteger(value, 1.0, 2147483647.0);
    } else if (key == "segmentBoundaryConfidence" || key == "inlineEnglishPromoteThreshold") {
      valid = value.IsNumber() && std::isfinite(value.AsNumber()) &&
              value.AsNumber() >= 0.0 && value.AsNumber() <= 1.0;
    } else if (key == "aiBackend") {
      valid = IsStringEnum(value, {"none", "openai", "local-zenzai"});
    } else if (key == "openAiTimeoutMs") {
      valid = IsInteger(value, 1000.0, 120000.0);
    } else if (key == "privacy") {
      valid = value.IsObject();
      if (valid) {
        for (const auto& [field, setting] : value.AsObject()) {
          if (field == "mode") {
            valid = valid &&
                    IsStringEnum(setting, {"normal", "private", "secure", "offline", "custom"});
          } else if (field == "crashReportConsent") {
            // Consent is sanitized independently of the existing AI privacy axes.
            continue;
          } else if (field == "secureApps") {
            valid = valid && setting.IsArray() &&
                    std::all_of(setting.AsArray().begin(), setting.AsArray().end(),
                                [](const auto& item) { return item.IsString(); });
          } else if (field == "showSecureIndicator" || field == "redactLogs" ||
                     field == "autoSecureInput" || field == "externalAiConsent") {
            valid = valid && setting.IsBool();
          } else if (field == "custom" && setting.IsObject()) {
            for (const auto& [axis, enabled] : setting.AsObject())
              valid = valid &&
                      (axis == "learning" || axis == "prediction" || axis == "aiCandidate" ||
                       axis == "externalAi" || axis == "detailedLogging") &&
                      enabled.IsBool();
          } else {
            valid = false;
          }
        }
      }
      if (!valid) {
        output.emplace(key, j::Object{{"mode", "secure"}});
        warnings->push_back("invalid privacy settings were restricted to secure");
        continue;
      }
      auto privacy = value.AsObject();
      if (const auto consent = privacy.find("crashReportConsent"); consent != privacy.end() &&
          !IsStringEnum(consent->second, {"off", "local"})) {
        consent->second = j::Value("off");
        warnings->push_back("invalid crash report consent was disabled");
      }
      output.emplace(key, j::Value(std::move(privacy)));
      continue;
    } else if (key == "backendPreference") {
      valid = IsStringEnum(value, {"auto", "cpu", "cuda", "vulkan", "winml", "directml", "npu"});
    } else if (key == "epPreference") {
      valid = IsStringEnum(value, {"auto", "npu", "gpu", "cpu"});
    } else if (key == "powerProfile") {
      valid = IsStringEnum(value, {"auto", "performance", "battery_saver"});
    } else if (key == "inferenceThreads") {
      valid = IsInteger(value, 0.0, 8.0);
    } else if (key == "maxCandidates") {
      valid = IsInteger(value, 1.0, 32.0);
    } else if (key == "emojiMaxCandidates") {
      valid = IsInteger(value, 1.0, 50.0);
    } else if (key == "emojiTriggerMinQueryLength") {
      valid = IsInteger(value, 1.0, 8.0);
    } else if (key == "typoCorrectionMode") {
      valid = IsStringEnum(value, {"off", "suggest", "auto_replace"});
    } else if (key == "typoMinCount") {
      valid = IsInteger(value, 1.0, 100.0);
    } else if (key == "maxContextLength") {
      valid = IsInteger(value, 0.0, 30.0);
    } else if (key == "batchRomajiPreviewStyle") {
      valid = IsStringEnum(value, {"kana", "romaji"});
    } else if (key == "batchConversionMode") {
      valid = IsStringEnum(value, {"neural", "ai-cleanup"});
    } else if (key == "model" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeModel(value.AsObject(), warnings)));
      continue;
    } else if (key == "reranker" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeReranker(value.AsObject(), warnings)));
      continue;
    } else if (key == "dictionary" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeDictionary(value.AsObject(), warnings)));
      continue;
    } else if (key == "autoWordRegistration" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeAutoWordRegistration(value.AsObject(), warnings)));
      continue;
    } else if (key == "typoCorrection" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeTypoCorrection(value.AsObject(), warnings)));
      continue;
    } else if (key == "autoUpdate" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeAutoUpdate(value.AsObject(), warnings)));
      continue;
    } else if (key == "safeMode" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeSafeMode(value.AsObject(), warnings)));
      continue;
    } else if (key == "promptPrefixByApp" && value.IsObject()) {
      output.emplace(key, j::Value(SanitizeStringMap(value.AsObject(), warnings)));
      continue;
    } else if (key == "profilesByApp" && value.IsObject()) {
      output.emplace(key, j::Value(azookey::core::SanitizeAppProfiles(value.AsObject(), warnings)));
      continue;
    }

    if (valid) {
      output.emplace(key, value);
    } else {
      warnings->push_back(key + " was removed because it is unknown or invalid");
    }
  }
  return output;
}

std::optional<std::string> ReadTextFile(const std::filesystem::path& path, std::string* error) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    if (error) *error = "failed to open settings.json";
    return std::nullopt;
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  if (input.bad()) {
    if (error) *error = "failed to read settings.json";
    return std::nullopt;
  }
  return buffer.str();
}

std::optional<std::filesystem::path> QuarantineInvalidFile(const std::filesystem::path& path,
                                                           std::optional<std::string>* error) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return std::nullopt;

  for (int i = 0; i < 100; ++i) {
    auto candidate = path;
    candidate += (i == 0) ? ".invalid" : ".invalid." + std::to_string(i);
    if (std::filesystem::exists(candidate, ec)) continue;

    std::filesystem::rename(path, candidate, ec);
    if (!ec) return candidate;
    if (error) *error = "failed to quarantine invalid settings.json: " + ec.message();
    return std::nullopt;
  }
  if (error) *error = "failed to quarantine invalid settings.json: no available suffix";
  return std::nullopt;
}

j::Object ReadAndSanitize(const std::filesystem::path& path, SettingsDocumentStatus* status,
                          std::optional<std::string>* error, std::vector<std::string>* warnings) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    *status = SettingsDocumentStatus::ReadError;
    *error = "failed to inspect settings.json: " + ec.message();
    return {};
  }
  if (!exists) {
    *status = SettingsDocumentStatus::Missing;
    return {};
  }
  std::string read_error;
  const auto content = ReadTextFile(path, &read_error);
  if (!content) {
    *status = SettingsDocumentStatus::ReadError;
    *error = std::move(read_error);
    return {};
  }
  const auto parsed = j::Parse(*content);
  if (!parsed || !parsed->IsObject()) {
    *status = SettingsDocumentStatus::Invalid;
    *error = "invalid settings.json";
    return {};
  }
  *status = SettingsDocumentStatus::Loaded;
  return SanitizeRoot(parsed->AsObject(), warnings);
}

// The load warning for a stored API key that cannot be decrypted.
constexpr std::string_view kUndecryptableApiKeyWarning = "openAiApiKey could not be decrypted";

// The dictionary keys in schema order, paired with their EditableSettings field.
constexpr std::pair<std::string_view, bool DictionarySettings::*> kDictionaryFields[] = {
    {"sudachiEnabled", &DictionarySettings::sudachi_enabled},
    {"neologdEnabled", &DictionarySettings::neologd_enabled},
    {"namedEntityEnabled", &DictionarySettings::named_entity_enabled},
    {"technicalTermsEnabled", &DictionarySettings::technical_terms_enabled},
    {"userDictionaryEnabled", &DictionarySettings::user_dictionary_enabled},
    {"autoWordsEnabled", &DictionarySettings::auto_words_enabled},
};

DictionarySettings ExtractDictionarySettings(const j::Object& root) {
  DictionarySettings dictionary;
  const auto it = root.find("dictionary");
  if (it == root.end() || !it->second.IsObject()) return dictionary;
  for (const auto& [key, field] : kDictionaryFields) {
    if (const auto value = it->second.GetBool(key)) dictionary.*field = *value;
  }
  return dictionary;
}

const j::Value* FindPath(const j::Object& root, std::string_view path) {
  const j::Object* object = &root;
  while (true) {
    const auto dot = path.find('.');
    const auto it = object->find(std::string(path.substr(0, dot)));
    if (it == object->end()) return nullptr;
    if (dot == std::string_view::npos) return &it->second;
    if (!it->second.IsObject()) return nullptr;
    object = &it->second.AsObject();
    path.remove_prefix(dot + 1);
  }
}

// Sets a leaf, creating or copying the enclosing objects so their other members survive.
void SetPath(j::Object* root, std::string_view path, j::Value value) {
  const auto dot = path.find('.');
  const std::string key(path.substr(0, dot));
  if (dot == std::string_view::npos) {
    (*root)[key] = std::move(value);
    return;
  }
  j::Object child;
  if (const auto it = root->find(key); it != root->end() && it->second.IsObject()) {
    child = it->second.AsObject();
  }
  SetPath(&child, path.substr(dot + 1), std::move(value));
  (*root)[key] = j::Value(std::move(child));
}

// Compatibility value for a Host that reads only the root key.
std::string LegacyTypoCorrectionMode(const std::string& mode) {
  return mode == "aggressive" ? "auto_replace" : mode == "rank" ? "suggest" : mode;
}

// typo-correction-learning-spec section 12.14: the mode the Host converts with,
// with the validated v2 key taking precedence over the legacy root key.
std::optional<std::string> EffectiveTypoCorrectionMode(const j::Object& root) {
  if (const auto* enabled = FindPath(root, "typoCorrection.enabled"); enabled && !enabled->AsBool())
    return "off";
  if (const auto* v2 = FindPath(root, kTypoModePath)) return v2->AsString();
  if (const auto* v1 = FindPath(root, "typoCorrectionMode")) {
    const auto& mode = v1->AsString();
    return mode == "auto_replace" ? "aggressive" : mode;
  }
  return std::nullopt;
}

std::optional<SettingValue> FromJson(const SettingField& field, const j::Value& value) {
  std::optional<SettingValue> result;
  switch (field.kind) {
    case SettingKind::Bool:
      if (value.IsBool()) result = value.AsBool();
      break;
    case SettingKind::Integer:
      if (value.IsNumber() && std::isfinite(value.AsNumber()) &&
          std::floor(value.AsNumber()) == value.AsNumber() &&
          std::abs(value.AsNumber()) <= 9007199254740992.0) {
        result = static_cast<int64_t>(value.AsNumber());
      }
      break;
    case SettingKind::Number:
      if (value.IsNumber()) result = value.AsNumber();
      break;
    case SettingKind::Enum:
    case SettingKind::String:
      if (value.IsString()) result = value.AsString();
      break;
    case SettingKind::StringList:
      if (value.IsArray()) {
        std::vector<std::string> items;
        for (const auto& item : value.AsArray()) {
          if (!item.IsString()) return std::nullopt;
          items.push_back(item.AsString());
        }
        result = std::move(items);
      }
      break;
  }
  if (result && ValidateSettingValue(field, *result)) return std::nullopt;
  return result;
}

j::Value ToJson(const SettingValue& value) {
  if (const auto* flag = std::get_if<bool>(&value)) return j::Value(*flag);
  if (const auto* number = std::get_if<int64_t>(&value)) return j::Value(*number);
  if (const auto* number = std::get_if<double>(&value)) return j::Value(*number);
  if (const auto* text = std::get_if<std::string>(&value)) return j::Value(*text);
  j::Array items;
  for (const auto& item : std::get<std::vector<std::string>>(value)) items.emplace_back(item);
  return j::Value(std::move(items));
}

EditableSettings ExtractEditableSettings(const j::Object& root,
                                         std::vector<std::string>* warnings) {
  EditableSettings settings;
  if (const auto it = root.find("openAiApiKey"); it != root.end() && it->second.IsString()) {
    const auto key = azookey::learning::UnprotectSecret(it->second.AsString());
    if (key) {
      settings.openai_api_key = key.value;
    } else {
      settings.openai_api_key_unavailable = true;
      warnings->push_back(std::string(kUndecryptableApiKeyWarning));
    }
  }
  if (const auto privacy = root.find("privacy"); privacy != root.end() && privacy->second.IsObject()) {
    if (const auto consent = privacy->second.AsObject().find("crashReportConsent");
        consent != privacy->second.AsObject().end() && consent->second.IsString())
      settings.crash_report_consent = consent->second.AsString();
  }
  if (const auto it = root.find("logLevel"); it != root.end() && it->second.IsString()) {
    settings.log_level = it->second.AsString();
  }
  if (const auto* enabled = FindPath(root, kExposureTraceEnabledPath); enabled && enabled->IsBool())
    settings.exposure_trace_enabled = enabled->AsBool();
  settings.dictionary = ExtractDictionarySettings(root);
  settings.dictionary_loaded = settings.dictionary;
  if (const auto it = root.find("profilesByApp"); it != root.end() && it->second.IsObject()) {
    settings.profiles_by_app = ParseAppProfiles(it->second.AsObject());
  } else {
    settings.profiles_by_app = AppProfiles{};
  }
  settings.profiles_by_app_loaded = settings.profiles_by_app;
  if (const auto it = root.find("promptPrefixByApp"); it != root.end() && it->second.IsObject()) {
    for (const auto& [app, prefix] : it->second.AsObject()) {
      if (prefix.IsString()) settings.legacy_prompt_prefixes.emplace(app, prefix.AsString());
    }
  }
  for (const auto& field : GenericSettingFields()) {
    if (const auto* stored = FindPath(root, field.path)) {
      if (auto value = FromJson(field, *stored)) settings.values.emplace(field.path, *value);
    }
  }
  settings.typo_mode_loaded = EffectiveTypoCorrectionMode(root);
  if (settings.typo_mode_loaded)
    settings.values.insert_or_assign(std::string(kTypoModePath), *settings.typo_mode_loaded);
  if (const auto* safe_mode = FindPath(root, "safeMode"); safe_mode && safe_mode->IsObject()) {
    settings.safe_mode_enabled = safe_mode->GetBool("enabled").value_or(false);
    settings.safe_mode_entered_at = safe_mode->GetString("enteredAt").value_or("");
    settings.safe_mode_last_crash_count = safe_mode->GetInt("lastCrashCount").value_or(0);
  }
  const auto model_it = root.find("model");
  if (model_it == root.end() || !model_it->second.IsObject()) return settings;
  const auto& model = model_it->second.AsObject();
  if (const auto it = model.find("enabled"); it != model.end() && it->second.IsBool()) {
    settings.model_enabled = it->second.AsBool();
  }
  if (const auto it = model.find("selectedPath"); it != model.end() && it->second.IsString()) {
    settings.model_selected_path = it->second.AsString();
  }
  if (const auto it = model.find("benchmarkHistory"); it != model.end() && it->second.IsArray()) {
    for (const auto& item : it->second.AsArray()) {
      if (!item.IsObject()) continue;
      BenchmarkHistoryEntry entry;
      entry.path = item.GetString("path").value_or(
          item.GetString("model").value_or(item.GetString("model_path").value_or("")));
      entry.completed_at = item.GetString("completedAt").value_or("");
      entry.backend = item.GetString("backend").value_or("");
      entry.status = item.GetString("status").value_or("");
      entry.p50_ms = item.GetNumber("p50_ms");
      entry.p95_ms = item.GetNumber("p95_ms");
      entry.p99_ms = item.GetNumber("p99_ms");
      entry.load_ms = item.GetNumber("load_ms");
      entry.rss_mb = item.GetNumber("rss_mb");
      entry.vram_mb = item.GetNumber("vram_mb");
      if (const auto completed = item.GetUInt("iterations_completed");
          completed && *completed <= UINT32_MAX) {
        entry.iterations_completed = static_cast<uint32_t>(*completed);
      }
      entry.error = item.GetString("error");
      settings.benchmark_history.push_back(std::move(entry));
    }
  }
  if (const auto it = model.find("backendPreference"); it != model.end() && it->second.IsString()) {
    const auto& value = it->second.AsString();
    if (value == "auto" || value == "cpu") {
      settings.model_backend_preference = value;
    } else {
      settings.model_backend_preference.reset();
      settings.hidden_backend_preference = value;
    }
  }
  return settings;
}

// The caller holds the shared settings file lock through the final replacement.
std::optional<j::Object> ReadSettingsForSave(const std::filesystem::path& path,
                                             SettingsDocumentStatus& read_status,
                                             SettingsSaveResult& result) {
  std::optional<std::string> read_error;
  auto root = ReadAndSanitize(path, &read_status, &read_error, &result.warnings);
  if (read_status == SettingsDocumentStatus::ReadError) {
    result.error = read_error.value_or("failed to read settings.json");
    return std::nullopt;
  }
  return root;
}

void ReplaceSettingsFile(const std::filesystem::path& path, j::Object root,
                         SettingsDocumentStatus read_status, SettingsSaveResult& result) {
  if (const auto it = root.find("openAiApiKey"); it != root.end() && it->second.IsString() &&
                                                 !it->second.AsString().empty() &&
                                                 it->second.AsString().rfind("dpapi:", 0) != 0) {
    const auto protected_key = azookey::learning::ProtectSecret(it->second.AsString());
    if (!protected_key) {
      result.error = "failed to protect OpenAI API key";
      return;
    }
    it->second = j::Value(protected_key.value);
  }

  std::string serialized = j::Stringify(j::Value(std::move(root)));
  serialized.push_back('\n');
  if (read_status == SettingsDocumentStatus::Invalid) {
    result.quarantined_path = QuarantineInvalidFile(path, &result.error);
    if (!result.quarantined_path) return;
    result.warnings.push_back("invalid settings.json was quarantined before save");
  }
  if (!azookey::learning::WriteTextFileAtomically(path, serialized)) {
    result.error = "failed to atomically replace settings.json";
    return;
  }
  result.ok = true;
}

}  // namespace

std::optional<std::filesystem::path> DefaultSettingsPath() {
#ifdef _WIN32
  const DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
  if (size == 0) return std::nullopt;
  std::wstring value(size, L'\0');
  const DWORD written = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), size);
  if (written == 0 || written >= size) return std::nullopt;
  value.resize(written);
  return std::filesystem::path(value) / L"azooKey" / L"config" / L"settings.json";
#else
  const char* value = std::getenv("LOCALAPPDATA");
  if (!value || *value == '\0') return std::nullopt;
  return std::filesystem::path(value) / "azooKey" / "config" / "settings.json";
#endif
}

SettingsDocumentResult LoadSettingsDocument(const std::filesystem::path& path,
                                            std::chrono::milliseconds lock_timeout) {
  SettingsDocumentResult result;
  auto lock = azookey::learning::AcquireExclusiveFileLockForPath(path, lock_timeout);
  if (!lock) {
    result.status = SettingsDocumentStatus::LockUnavailable;
    result.error = "settings.json is busy; try again";
    return result;
  }
  const auto root = ReadAndSanitize(path, &result.status, &result.error, &result.warnings);
  result.settings = ExtractEditableSettings(root, &result.warnings);
  return result;
}

SettingsSaveResult SaveSettingsDocument(const std::filesystem::path& path,
                                        const EditableSettings& settings,
                                        std::chrono::milliseconds lock_timeout) {
  SettingsSaveResult result;
  if (settings.crash_report_consent != "off" && settings.crash_report_consent != "local") {
    result.error = "invalid crash report consent";
    return result;
  }
  if (settings.model_backend_preference && *settings.model_backend_preference != "auto" &&
      *settings.model_backend_preference != "cpu") {
    result.error = "invalid model backend preference";
    return result;
  }
  if (settings.log_level != "error" && settings.log_level != "warn" &&
      settings.log_level != "info" && settings.log_level != "debug") {
    result.error = "invalid log level";
    return result;
  }
  for (const auto& [setting, value] : settings.values) {
    const auto* field = FindSettingField(setting);
    const auto problem =
        field ? ValidateSettingValue(*field, value) : std::optional<std::string>("unknown setting");
    if (problem) {
      result.error = setting + ": " + *problem;
      result.invalid_setting = setting;
      return result;
    }
  }
  const bool write_profiles =
      settings.profiles_by_app && settings.profiles_by_app != settings.profiles_by_app_loaded;
  if (write_profiles) {
    if (const auto problem = ValidateAppProfiles(*settings.profiles_by_app)) {
      result.error = "profilesByApp: " + *problem;
      result.invalid_setting = "profilesByApp";
      return result;
    }
  }
  auto lock = azookey::learning::AcquireExclusiveFileLockForPath(path, lock_timeout);
  if (!lock) {
    result.error = "settings.json is busy; no changes were written";
    return result;
  }

  SettingsDocumentStatus read_status = SettingsDocumentStatus::Missing;
  auto document = ReadSettingsForSave(path, read_status, result);
  if (!document) return result;
  auto& root = *document;

  j::Object model;
  if (const auto it = root.find("model"); it != root.end() && it->second.IsObject()) {
    model = it->second.AsObject();
  }
  model["enabled"] = j::Value(settings.model_enabled);
  model["selectedPath"] = j::Value(settings.model_selected_path);
  if (settings.model_backend_preference) {
    model["backendPreference"] = j::Value(*settings.model_backend_preference);
  }
  root["model"] = j::Value(std::move(model));
  root["logLevel"] = j::Value(settings.log_level);
  j::Object privacy;
  if (const auto current = root.find("privacy"); current != root.end() && current->second.IsObject())
    privacy = current->second.AsObject();
  privacy["crashReportConsent"] = j::Value(settings.crash_report_consent);
  root["privacy"] = j::Value(std::move(privacy));
  root.erase("backendPreference");
  // A key is written only when it is already on disk or differs from the schema default, so
  // files keep inheriting defaults for keys the user never changed (section 3.7 write-back).
  if (settings.dictionary) {
    const DictionarySettings defaults;
    for (const auto& [key, field] : kDictionaryFields) {
      const std::string dictionary_path = "dictionary." + std::string(key);
      const bool value = (*settings.dictionary).*field;
      // A switch left as loaded keeps whatever is on disk now, even if it changed since.
      if (settings.dictionary_loaded && value == (*settings.dictionary_loaded).*field) continue;
      if (FindPath(root, dictionary_path) || value != defaults.*field) {
        SetPath(&root, dictionary_path, j::Value(value));
      }
    }
  }
  if (write_profiles) {
    root["profilesByApp"] = j::Value(AppProfilesToJson(*settings.profiles_by_app));
  }
  for (const auto& [setting, value] : settings.values) {
    if (setting == kTypoModePath) continue;
    const auto* field = FindSettingField(setting);
    if (FindPath(root, setting) || value != field->default_value) {
      SetPath(&root, setting, ToJson(value));
    }
  }
  // Only a mode edit synchronizes the two keys, including when saving a loaded snapshot.
  if (const auto chosen = settings.values.find(kTypoModePath); chosen != settings.values.end()) {
    const auto& mode = std::get<std::string>(chosen->second);
    if (mode != settings.typo_mode_loaded) {
      SetPath(&root, kTypoModePath, j::Value(mode));
      const auto legacy = LegacyTypoCorrectionMode(mode);
      if (FindPath(root, "typoCorrectionMode") || legacy != "suggest") {
        SetPath(&root, "typoCorrectionMode", j::Value(legacy));
      }
      if (mode != "off" && FindPath(root, "typoCorrection.enabled")) {
        SetPath(&root, "typoCorrection.enabled", j::Value(true));
      }
    }
  }
  const bool ranking_edited = settings.values.contains(kTypoRankingConfidencePath);
  if (ranking_edited || settings.values.contains(kTypoTopConfidencePath)) {
    // Validate the pair after merging the edit with the locked file, including inherited defaults.
    const auto confidence = [&root](std::string_view key) {
      if (const auto* stored = FindPath(root, key)) return stored->AsNumber();
      return std::get<double>(FindSettingField(key)->default_value);
    };
    if (!(confidence(kTypoRankingConfidencePath) < confidence(kTypoTopConfidencePath))) {
      result.error = "typo correction ranking confidence must be below top candidate confidence";
      result.invalid_setting =
          std::string(ranking_edited ? kTypoRankingConfidencePath : kTypoTopConfidencePath);
      result.typo_confidences_out_of_order = true;
      return result;
    }
  }
  if (settings.clear_safe_mode && FindPath(root, "safeMode.enabled")) {
    // The Host may have entered SafeMode again since the user asked; that entry is not cleared.
    const auto* entered_at = FindPath(root, "safeMode.enteredAt");
    const std::string current = entered_at && entered_at->IsString() ? entered_at->AsString() : "";
    if (current == settings.safe_mode_entered_at) {
      SetPath(&root, "safeMode.enabled", j::Value(false));
    } else {
      result.safe_mode_reentered = true;
    }
  }

  if (settings.openai_api_key_changed) {
    if (settings.openai_api_key.empty()) {
      root["openAiApiKey"] = j::Value("");
    } else {
      const auto protected_key = azookey::learning::ProtectSecret(settings.openai_api_key);
      if (!protected_key) {
        result.error = "failed to protect OpenAI API key";
        return result;
      }
      root["openAiApiKey"] = j::Value(protected_key.value);
    }
  }
  ReplaceSettingsFile(path, std::move(root), read_status, result);
  return result;
}

SettingsSaveResult SaveExposureTraceSetting(const std::filesystem::path& path, bool enabled,
                                            std::chrono::milliseconds lock_timeout) {
  SettingsSaveResult result;
  const auto lock = azookey::learning::AcquireExclusiveFileLockForPath(path, lock_timeout);
  if (!lock) {
    result.error = "settings.json is busy; no changes were written";
    return result;
  }
  SettingsDocumentStatus read_status = SettingsDocumentStatus::Missing;
  auto root = ReadSettingsForSave(path, read_status, result);
  if (!root) return result;
  if (enabled || FindPath(*root, kExposureTraceEnabledPath)) {
    SetPath(&*root, kExposureTraceEnabledPath, j::Value(enabled));
  }
  ReplaceSettingsFile(path, std::move(*root), read_status, result);
  return result;
}

std::vector<std::string> SettingsRequiringHostRestart(const EditableSettings& before,
                                                      const EditableSettings& after) {
  const auto neologd = [](const EditableSettings& settings) {
    return settings.dictionary.value_or(DictionarySettings{}).neologd_enabled;
  };
  std::vector<std::string> keys;
  if (!neologd(before) && neologd(after)) keys.emplace_back("dictionary.neologdEnabled");
  return keys;
}

std::vector<std::string> ChangedSettingPaths(const EditableSettings& edited,
                                             const EditableSettings& loaded) {
  std::vector<std::string> paths;
  if (edited.model_enabled != loaded.model_enabled) paths.emplace_back("model.enabled");
  // An unset preference keeps the stored value that this UI cannot select.
  if (edited.model_backend_preference &&
      edited.model_backend_preference != loaded.model_backend_preference) {
    paths.emplace_back("model.backendPreference");
  }
  if (edited.model_selected_path != loaded.model_selected_path) {
    paths.emplace_back("model.selectedPath");
  }
  if (edited.openai_api_key_changed) paths.emplace_back("openAiApiKey");
  if (edited.log_level != loaded.log_level) paths.emplace_back("logLevel");
  if (edited.crash_report_consent != loaded.crash_report_consent) {
    paths.emplace_back("privacy.crashReportConsent");
  }
  if (edited.dictionary) {
    const auto before = loaded.dictionary.value_or(DictionarySettings{});
    for (const auto& [key, field] : kDictionaryFields) {
      if ((*edited.dictionary).*field != before.*field) {
        paths.emplace_back("dictionary." + std::string(key));
      }
    }
  }
  if (edited.profiles_by_app && edited.profiles_by_app != loaded.profiles_by_app) {
    paths.emplace_back("profilesByApp");
  }
  if (edited.clear_safe_mode) paths.emplace_back("safeMode.enabled");
  for (const auto& [path, value] : ChangedSettingValues(edited.values, loaded.values)) {
    paths.push_back(path);
  }
  return paths;
}

bool SaveRepairsLoadedDocument(const SettingsDocumentResult& result) {
  if (result.status == SettingsDocumentStatus::LockUnavailable ||
      result.status == SettingsDocumentStatus::ReadError) {
    return false;
  }
  if (result.status == SettingsDocumentStatus::Invalid) return true;
  // A key that cannot be decrypted is kept by a save until it is replaced, so it is not repaired.
  return std::any_of(
      result.warnings.begin(), result.warnings.end(),
      [](const std::string& warning) { return warning != kUndecryptableApiKeyWarning; });
}

bool SaveBarAllowsSave(bool can_write, bool saving, size_t changed_count, bool repair_pending) {
  return can_write && !saving && (changed_count > 0 || repair_pending);
}

bool PaneShowsSaveBar(std::wstring_view pane_tag) {
  return pane_tag != L"learning" && pane_tag != L"proofread";
}

}  // namespace azookey::settings
