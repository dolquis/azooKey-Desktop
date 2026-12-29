#include "Diagnostics.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off: Windows.h must precede headers that depend on Win32 types.
#include <Windows.h>
#include <TlHelp32.h>
#include <imm.h>
#include <msctf.h>
#include <winternl.h>
// clang-format on
#endif

#include "SettingsSchema.h"
#include "azookey/core/AiPrivacy.h"
#include "azookey/core/AppProfileResolver.h"
#include "azookey/core/CrashRetention.h"
#include "azookey/core/GgufHeader.h"
#include "azookey/core/OnnxGenAiModel.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/core/Redaction.h"
#include "azookey/core/UtcTimestamp.h"
#include "azookey/host/UserDataPaths.h"
#include "azookey/ipc/HandshakeToken.h"
#include "azookey/ipc/Json.h"
#include "azookey/ipc/Messages.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/TraceId.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/logging/RuntimeLogger.h"
#include "azookey/tsf/TextServiceFactory.h"

namespace azookey::diagnostics {

namespace {

namespace j = ::azookey::ipc::json;

constexpr uint32_t kHandshakeTimeoutMs = 3000;
constexpr uint32_t kConnectTimeoutMs = 500;
constexpr uint32_t kPingTimeoutMs = 500;
constexpr uint32_t kDiagnosticsTimeoutMs = 1000;
constexpr auto kLogCollectionAge = std::chrono::hours(24 * 7);
constexpr auto kStaleLogProbeAge = std::chrono::hours(24);
constexpr uintmax_t kMaxCollectedLogFileBytes = 1 * 1024 * 1024;
constexpr uintmax_t kMaxCollectedLogBytes = 8 * 1024 * 1024;
constexpr std::string_view kLogProbePrefix = ".azookey-diag-write-probe-";

uint64_t NowMs() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

Status Worst(Status left, Status right) {
  return static_cast<int>(left) >= static_cast<int>(right) ? left : right;
}

std::string JsonObject(j::Object object) { return j::Stringify(j::Value(std::move(object))); }

void AddCheck(Report& report, std::string id, std::string name, Status status, std::string message,
              j::Object details = {}) {
  report.status = Worst(report.status, status);
  report.checks.push_back(
      {std::move(id), std::move(name), status, std::move(message), JsonObject(std::move(details))});
}

std::optional<std::string> ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return std::nullopt;
  std::ostringstream buffer;
  buffer << input.rdbuf();
  if (!input.good() && !input.eof()) return std::nullopt;
  return buffer.str();
}

const Check* FindCheck(const Report& report, std::string_view id) {
  const auto found = std::find_if(report.checks.begin(), report.checks.end(),
                                  [&](const Check& check) { return check.id == id; });
  return found == report.checks.end() ? nullptr : &*found;
}

Status CheckStatus(const Report& report, std::string_view id) {
  const auto* check = FindCheck(report, id);
  return check ? check->status : Status::Error;
}

bool RepairRequired(std::string_view id, Status status) {
  return id == "D-002" ? status == Status::Error : status != Status::Ok;
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

j::Value RedactValue(const j::Value& value, std::string_view key = {}) {
  if (!key.empty() && (logging::IsSensitiveRuntimeLogField(key) || key == "openAiApiKey")) {
    return j::Value("***redacted***");
  }
  if (value.IsObject()) {
    j::Object redacted;
    for (const auto& [child_key, child] : value.AsObject()) {
      redacted.emplace(child_key, RedactValue(child, child_key));
    }
    return j::Value(std::move(redacted));
  }
  if (value.IsArray()) {
    j::Array redacted;
    redacted.reserve(value.AsArray().size());
    for (const auto& child : value.AsArray()) redacted.emplace_back(RedactValue(child));
    return j::Value(std::move(redacted));
  }
  return value;
}

bool JsonValueEquals(const j::Value& left, const j::Value& right) {
  if (left.data.index() != right.data.index()) return false;
  if (left.IsNull()) return true;
  if (left.IsBool()) return left.AsBool() == right.AsBool();
  if (left.IsNumber()) return left.AsNumber() == right.AsNumber();
  if (left.IsString()) return left.AsString() == right.AsString();
  return j::Stringify(left) == j::Stringify(right);
}

bool MatchesType(const j::Value& value, std::string_view type) {
  if (type == "object") return value.IsObject();
  if (type == "array") return value.IsArray();
  if (type == "string") return value.IsString();
  if (type == "boolean") return value.IsBool();
  if (type == "number") return value.IsNumber();
  if (type == "integer") {
    if (!value.IsNumber()) return false;
    const double number = value.AsNumber();
    return number >= static_cast<double>(std::numeric_limits<int64_t>::min()) &&
           number <= static_cast<double>(std::numeric_limits<int64_t>::max()) &&
           number == static_cast<double>(static_cast<int64_t>(number));
  }
  if (type == "null") return value.IsNull();
  return true;
}

bool ValidateJsonSchema(const j::Value& value, const j::Value& schema) {
  if (!schema.IsObject()) return true;
  if (const auto type = schema.GetString("type"); type && !MatchesType(value, *type)) return false;
  if (const auto* types = schema.GetArray("type")) {
    if (!std::any_of(types->begin(), types->end(), [&](const auto& type) {
          return type.IsString() && MatchesType(value, type.AsString());
        })) {
      return false;
    }
  }
  if (const auto* values = schema.GetArray("enum")) {
    const bool matched = std::any_of(values->begin(), values->end(), [&](const auto& candidate) {
      return JsonValueEquals(value, candidate);
    });
    if (!matched) return false;
  }
  if (value.IsNumber()) {
    if (const auto minimum = schema.GetNumber("minimum"); minimum && value.AsNumber() < *minimum) {
      return false;
    }
    if (const auto maximum = schema.GetNumber("maximum"); maximum && value.AsNumber() > *maximum) {
      return false;
    }
  }
  if (value.IsString()) {
    const auto& text = value.AsString();
    const auto length = static_cast<uint64_t>(std::count_if(
        text.begin(), text.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; }));
    if (const auto minimum = schema.GetUInt("minLength"); minimum && length < *minimum) {
      return false;
    }
    if (const auto pattern = schema.GetString("pattern")) {
      try {
        if (!std::regex_search(text, std::regex(*pattern))) return false;
      } catch (const std::regex_error&) {
        return false;
      }
    }
    // The embedded schema's date-time field also requires UTC second precision.
    if (const auto format = schema.GetString("format");
        format && *format == "date-time" && !core::IsUtcSecondTimestamp(text)) {
      return false;
    }
  }
  if (value.IsObject()) {
    if (const auto* required = schema.GetArray("required")) {
      for (const auto& key : *required) {
        if (!key.IsString() || !value.Find(key.AsString())) return false;
      }
    }
    const auto* properties = schema.FindObject("properties");
    const bool allow_additional = !schema.Find("additionalProperties") ||
                                  !schema.Find("additionalProperties")->IsBool() ||
                                  schema.Find("additionalProperties")->AsBool();
    for (const auto& [key, child] : value.AsObject()) {
      const j::Value* child_schema = nullptr;
      if (properties) {
        const auto found = properties->find(key);
        if (found != properties->end()) child_schema = &found->second;
      }
      if (!child_schema) {
        if (!allow_additional) return false;
        continue;
      }
      if (!ValidateJsonSchema(child, *child_schema)) return false;
    }
  }
  if (value.IsArray()) {
    if (const auto maximum = schema.GetUInt("maxItems");
        maximum && value.AsArray().size() > *maximum) {
      return false;
    }
    if (const auto* item_schema = schema.Find("items")) {
      for (const auto& child : value.AsArray()) {
        if (!ValidateJsonSchema(child, *item_schema)) return false;
      }
    }
  }
  return true;
}

bool SchemaUsesOnlySupportedKeywords(const j::Value& schema) {
  if (!schema.IsObject()) return true;
  constexpr std::array<std::string_view, 16> supported = {
      "$schema",    "additionalProperties",
      "default",    "description",
      "enum",       "format",
      "items",      "maximum",
      "maxItems",   "minimum",
      "minLength",  "pattern",
      "properties", "required",
      "title",      "type",
  };
  for (const auto& [key, value] : schema.AsObject()) {
    if (std::find(supported.begin(), supported.end(), key) == supported.end()) return false;
    if (key == "format" && (!value.IsString() || value.AsString() != "date-time")) return false;
    if (key == "properties") {
      if (!value.IsObject()) return false;
      for (const auto& [_, child_schema] : value.AsObject()) {
        if (!SchemaUsesOnlySupportedKeywords(child_schema)) return false;
      }
    } else if (key == "items" && !SchemaUsesOnlySupportedKeywords(value)) {
      return false;
    }
  }
  return true;
}

bool MatchesSchemaType(const j::Value& value, const j::Value& schema) {
  if (const auto type = schema.GetString("type")) return MatchesType(value, *type);
  if (const auto* types = schema.GetArray("type")) {
    return std::any_of(types->begin(), types->end(), [&](const auto& type) {
      return type.IsString() && MatchesType(value, type.AsString());
    });
  }
  return false;
}

bool MatchesSchemaEnum(const j::Value& value, const j::Value& schema) {
  const auto* values = schema.GetArray("enum");
  return values && std::any_of(values->begin(), values->end(), [&](const auto& candidate) {
           return JsonValueEquals(value, candidate);
         });
}

// settings.redacted.json keeps a value only when its shape cannot carry body text or a credential.
// Names are judged by the RuntimeLogger body-field test (observability-spec section 7.6). Under a
// matching name, or inside a container with one, a value survives only where the embedded schema
// types it as boolean / integer / number, or as an enum string it matches. A path the schema does
// not know keeps numbers and booleans only, and a known path holding another type is redacted.
bool KeepSettingsScalar(const j::Value& value, const j::Value* schema, bool sensitive) {
  if (!schema) return !sensitive && (value.IsBool() || value.IsNumber());
  if (!MatchesSchemaType(value, *schema)) return false;
  return !value.IsString() || !sensitive || MatchesSchemaEnum(value, *schema);
}

bool IsEndpointSettingName(std::string_view key) {
  const auto lower = LowerAscii(std::string(key));
  return lower.find("endpoint") != std::string::npos || lower.ends_with("url");
}

// The userinfo, query and fragment of an endpoint can carry a credential. The scheme, host, port
// and path stay readable for diagnosis. A malformed endpoint may put '/' inside the userinfo, so
// everything up to the last '@' goes, even when that also hides the host. When a '?' or '#' comes
// before that '@', the two cannot be told apart and everything after the scheme goes.
std::string RedactUrlCredentials(const std::string& url) {
  constexpr std::string_view kRedactedPart = "***redacted***";
  const auto at = url.rfind('@');
  const auto cut = url.find_first_of("?#");
  const auto scheme = url.find("://");
  const auto is_alpha = [](unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
  };
  // Only a real scheme (RFC 3986: ALPHA *( ALPHA / DIGIT / "+" / "-" / ".")) stays in front.
  const bool has_scheme =
      scheme != std::string::npos && scheme > 0 && is_alpha(url[0]) &&
      std::all_of(url.begin() + 1, url.begin() + static_cast<std::ptrdiff_t>(scheme),
                  [&](unsigned char ch) {
                    return is_alpha(ch) || (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' ||
                           ch == '.';
                  });
  const auto scheme_end = has_scheme ? scheme + 3 : 0;
  // A percent-encoded '@', '?' or '#' hides where the userinfo or the query begins. When the
  // authority holds any '%', or the path holds one of those three encoded, everything after the
  // scheme goes.
  const auto authority_end = std::min(url.find_first_of("/?#", scheme_end), url.size());
  const auto path_end = std::min(url.find_first_of("?#", authority_end), url.size());
  const auto path = LowerAscii(url.substr(authority_end, path_end - authority_end));
  if (url.find('%', scheme_end) < authority_end || path.find("%3f") != std::string::npos ||
      path.find("%23") != std::string::npos || path.find("%40") != std::string::npos) {
    return url.substr(0, scheme_end) + std::string(kRedactedPart);
  }
  const auto limit = std::min(at, cut);
  const auto start = has_scheme && scheme + 3 <= limit ? scheme + 3 : 0;
  if (at != std::string::npos && cut != std::string::npos && cut < at) {
    return url.substr(0, start) + std::string(kRedactedPart);
  }
  std::string redacted = url.substr(0, cut);
  if (at != std::string::npos) {
    redacted = url.substr(0, start) + std::string(kRedactedPart) + url.substr(at, cut - at);
  }
  if (cut != std::string::npos) redacted += url[cut] + std::string(kRedactedPart);
  return redacted;
}

j::Value RedactSettingsValue(const j::Value& value, const j::Value* schema,
                             std::string_view key = {}, bool sensitive_parent = false) {
  const bool sensitive = sensitive_parent || key == "openAiApiKey" ||
                         (!key.empty() && logging::IsSensitiveRuntimeLogField(key));
  const j::Value* shape = schema && MatchesSchemaType(value, *schema) ? schema : nullptr;
  if (value.IsObject()) {
    if ((sensitive || schema) && !shape) return j::Value("***redacted***");
    const auto* properties = shape ? shape->FindObject("properties") : nullptr;
    const auto* additional = shape ? shape->Find("additionalProperties") : nullptr;
    j::Object redacted;
    std::size_t hidden_keys = 0;
    for (const auto& [child_key, child] : value.AsObject()) {
      const j::Value* child_schema = nullptr;
      std::string_view child_name = child_key;
      bool known_key = false;
      if (properties) {
        const auto found = properties->find(child_key);
        if (found != properties->end()) {
          child_schema = &found->second;
          known_key = true;
        }
      }
      if (!child_schema && additional && additional->IsObject()) {
        // Map keys such as app names and tag names are data, not field names.
        child_schema = additional;
        child_name = {};
        known_key = true;
      }
      // A key the schema does not name can itself carry text, so it is replaced by a numbered
      // placeholder. The name still steers the value's redaction through child_name.
      std::string out_key = child_key;
      if (!known_key) {
        do {
          out_key = "***redacted-key-" + std::to_string(++hidden_keys) + "***";
        } while (value.AsObject().contains(out_key));
      }
      redacted.emplace(std::move(out_key),
                       RedactSettingsValue(child, child_schema, child_name, sensitive));
    }
    return j::Value(std::move(redacted));
  }
  if (value.IsArray()) {
    if ((sensitive || schema) && !shape) return j::Value("***redacted***");
    const auto* items = shape ? shape->Find("items") : nullptr;
    j::Array redacted;
    redacted.reserve(value.AsArray().size());
    for (const auto& child : value.AsArray()) {
      redacted.emplace_back(
          RedactSettingsValue(child, items && items->IsObject() ? items : nullptr, {}, sensitive));
    }
    return j::Value(std::move(redacted));
  }
  if (!KeepSettingsScalar(value, schema, sensitive)) return j::Value("***redacted***");
  if (!value.IsString()) return value;
  // The free-text redaction runs on each kept string value, not on the serialized document: map
  // keys such as "task-x.exe" must stay as they are, and rewriting a key could collide with
  // another key.
  if (IsEndpointSettingName(key)) {
    return j::Value(core::RedactFreeText(RedactUrlCredentials(value.AsString())));
  }
  return j::Value(core::RedactFreeText(value.AsString()));
}

struct SettingsProbe {
  bool valid{true};
  bool missing{true};
  bool migration_available{false};
  bool model_enabled{true};
  std::string selected_path;
  DpapiState dpapi_state{DpapiState::NotRequired};
};

enum class SettingsFormat { Current, RegisteredLegacy, Invalid };

// The registered older formats of docs/diagnostics-compat-spec.md section 12.2.1. Register one here
// and there in the change that removes or renames a key. Removes them from `settings`.
bool RemoveRegisteredLegacySettings(j::Object& settings) {
  const auto dictionary = settings.find("dictionary");
  if (dictionary == settings.end() || !dictionary->second.IsObject()) return false;
  auto keys = dictionary->second.AsObject();
  const auto retired = keys.find("appSpecificDictionaryEnabled");
  if (retired == keys.end() || !retired->second.IsBool()) return false;
  keys.erase(retired);
  dictionary->second = j::Value(std::move(keys));
  return true;
}

SettingsFormat ClassifySettings(const std::optional<j::Value>& settings) {
  const auto schema = j::Parse(kSettingsSchemaJson);
  if (!settings || !settings->IsObject() || !schema) return SettingsFormat::Invalid;
  if (ValidateJsonSchema(*settings, *schema)) return SettingsFormat::Current;
  auto migrated = settings->AsObject();
  return RemoveRegisteredLegacySettings(migrated) &&
                 ValidateJsonSchema(j::Value(std::move(migrated)), *schema)
             ? SettingsFormat::RegisteredLegacy
             : SettingsFormat::Invalid;
}

bool RequiresOpenAiKey(const j::Value& settings) {
  const auto privacy = core::ParseAiPrivacy(settings);
  if (!privacy.ai || !privacy.external) return false;

  if (settings.GetString("aiBackend").value_or("none") == "openai") return true;

  const auto* profiles = settings.FindObject("profilesByApp");
  if (!profiles) return false;
  const auto resolver = core::AppProfileResolver::FromSettings(settings);
  for (const auto& [name, _] : *profiles) {
    // Resolve each configured profile with the same default and field overlay
    // rules as the runtime. A key may name a process or a window class.
    const core::ForegroundApp app{name, name, name != "default"};
    const auto resolved = resolver.Resolve(app);
    const auto backend = resolved.find("aiBackend");
    if (backend == resolved.end() || !backend->second.IsString() ||
        backend->second.AsString() != "openai") continue;
    const auto mode = resolved.find("privacyMode");
    const auto privacy_mode = mode != resolved.end() && mode->second.IsString()
                                  ? mode->second.AsString()
                                  : std::string("inherit");
    if (privacy_mode != "private" && privacy_mode != "secure") return true;
  }
  return false;
}

DpapiState ProbeDpapiSettings(const j::Value& settings, const learning::ByteCrypto& crypto) {
  if (!RequiresOpenAiKey(settings)) return DpapiState::NotRequired;
  const auto stored = settings.GetString("openAiApiKey").value_or("");
  if (stored.empty()) return DpapiState::MissingKey;
  if (!stored.starts_with("dpapi:")) return DpapiState::Plaintext;

  auto secret = learning::UnprotectSecret(stored, crypto);
  const auto status = secret.status;
  const bool nonempty = !secret.value.empty();
#ifdef _WIN32
  if (!secret.value.empty()) SecureZeroMemory(secret.value.data(), secret.value.size());
#else
  std::fill(secret.value.begin(), secret.value.end(), '\0');
#endif
  if (status == learning::SecretStatus::CryptoUnavailable) return DpapiState::Unavailable;
  return status == learning::SecretStatus::Ok && nonempty ? DpapiState::Decrypted
                                                          : DpapiState::DecryptFailed;
}

SettingsProbe ProbeSettings(const std::filesystem::path& path) {
  SettingsProbe result;
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return result;
  result.missing = false;
  const auto text = ReadTextFile(path);
  if (!text) {
    result.valid = false;
    result.dpapi_state = DpapiState::Unavailable;
    return result;
  }
  const auto value = j::Parse(*text);
  const auto format = ClassifySettings(value);
  if (format == SettingsFormat::Invalid) {
    result.valid = false;
    result.dpapi_state = DpapiState::Unavailable;
    return result;
  }
  result.migration_available = format == SettingsFormat::RegisteredLegacy;
  result.dpapi_state = ProbeDpapiSettings(*value, learning::DpapiCrypto());
  if (const auto* model = value->FindObject("model")) {
    const auto enabled = model->find("enabled");
    if (enabled != model->end() && enabled->second.IsBool()) {
      result.model_enabled = enabled->second.AsBool();
    }
    const auto selected = model->find("selectedPath");
    if (selected != model->end() && selected->second.IsString()) {
      result.selected_path = selected->second.AsString();
    }
  }
  return result;
}

std::filesystem::path ExpandEnvironmentPath(const std::string& path) {
#ifdef _WIN32
  if (path.empty()) return {};
  if (path.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) return {};
  const int wide_size =
      MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
  if (wide_size <= 0) return {};
  std::wstring wide(static_cast<size_t>(wide_size), L'\0');
  if (MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), wide.data(),
                          wide_size) != wide_size)
    return {};
  const DWORD needed = ExpandEnvironmentStringsW(wide.c_str(), nullptr, 0);
  if (needed == 0) return std::filesystem::path(wide);
  std::wstring expanded(needed, L'\0');
  if (ExpandEnvironmentStringsW(wide.c_str(), expanded.data(), needed) == 0) {
    return std::filesystem::path(wide);
  }
  if (!expanded.empty() && expanded.back() == L'\0') expanded.pop_back();
  return std::filesystem::path(expanded);
#else
  return std::filesystem::path(path);
#endif
}

bool PathsEquivalent(const std::string& left, const std::string& right) {
  if (left.empty() || right.empty()) return false;
  const auto normalized_left = ExpandEnvironmentPath(left).lexically_normal().native();
  const auto normalized_right = ExpandEnvironmentPath(right).lexically_normal().native();
  if (normalized_left.empty() || normalized_right.empty()) return false;
#ifdef _WIN32
  return CompareStringOrdinal(normalized_left.c_str(), -1, normalized_right.c_str(), -1, TRUE) ==
         CSTR_EQUAL;
#else
  return normalized_left == normalized_right;
#endif
}

bool ValidateModel(const std::filesystem::path& path) {
  std::error_code ec;
  if (std::filesystem::is_regular_file(path, ec) && !ec) {
    if (LowerAscii(core::PathToUtf8(path.extension())) != ".gguf") return false;
    // The Host loads through a selected link, so judge its target. The listing
    // skips links only to bound its directory walk.
    auto target = path;
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec))) {
      target = std::filesystem::canonical(path, ec);
      if (ec) return false;
    }
    return core::InspectGgufHeader(target).invalid_reason.empty();
  }
  ec.clear();
  return std::filesystem::is_directory(path, ec) && !ec &&
         core::InspectOnnxGenAiModel(path).invalid_reason.empty();
}

bool ProbeLearningStore(const std::filesystem::path& path, uint64_t* entries,
                        bool* migration_available = nullptr, bool* legacy_retained = nullptr) {
  *entries = 0;
  if (migration_available) *migration_available = false;
  if (legacy_retained) *legacy_retained = false;
  // The Host reads the v2 file once it exists and the M7 file before that.
  std::string text;
  auto source = learning::ReadProtectedText(learning::LearningStoreV2PathFor(path),
                                            learning::DpapiCrypto(), text);
  if (source != learning::ProtectedFileSource::Missing) {
    std::error_code ec;
    const bool retained = std::filesystem::exists(learning::EncryptedPathFor(path), ec);
    if (ec) {
      learning::SecureErase(text);
      return false;
    }
    if (legacy_retained) *legacy_retained = retained;
  }
  if (source == learning::ProtectedFileSource::Missing) {
    source = learning::ReadProtectedText(path, learning::DpapiCrypto(), text);
  }
  if (source == learning::ProtectedFileSource::Missing) return true;
  if (source == learning::ProtectedFileSource::Error) return false;
  const std::string_view view(text);
  const bool legacy_format =
      !text.empty() && !view.starts_with(learning::kLearningStoreEscapedTsvHeader);
  const auto rows = learning::CountValidLearningRows(view);
  if (rows) *entries = *rows;
  if (rows && migration_available) *migration_available = legacy_format;
  learning::SecureErase(text);
  return rows.has_value();
}

bool ProbeUserDictionary(const std::filesystem::path& path, uint64_t* entries,
                         uint64_t* skipped_entries) {
  *entries = 0;
  *skipped_entries = 0;
  std::string text;
  const auto source = learning::ReadProtectedText(path, learning::DpapiCrypto(), text);
  if (source == learning::ProtectedFileSource::Missing) return true;
  if (source == learning::ProtectedFileSource::Error) return false;
  const auto value = j::Parse(text);
  learning::SecureErase(text);
  if (!value || !value->IsObject()) return false;
  const auto* words = value->GetArray("entries");
  if (!words) return false;
  for (const auto& word : *words) {
    if (!word.IsObject() || !word.GetString("word") || !word.GetString("ruby")) {
      ++*skipped_entries;
      continue;
    }
    ++*entries;
  }
  return true;
}

#ifdef _WIN32
std::wstring GuidString(REFGUID guid) {
  std::array<wchar_t, 40> buffer{};
  const int length = StringFromGUID2(guid, buffer.data(), static_cast<int>(buffer.size()));
  return length > 0 ? std::wstring(buffer.data(), static_cast<size_t>(length - 1)) : std::wstring();
}

std::string WideToUtf8(std::wstring_view value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size,
                      nullptr, nullptr);
  return result;
}

std::optional<std::wstring> ReadRegistryString(HKEY root, const std::wstring& subkey,
                                               const wchar_t* value_name) {
  HKEY raw_key = nullptr;
  if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &raw_key) !=
      ERROR_SUCCESS) {
    return std::nullopt;
  }
  const auto close_key = [&]() { RegCloseKey(raw_key); };
  DWORD type = 0;
  DWORD bytes = 0;
  if (RegQueryValueExW(raw_key, value_name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
      (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
    close_key();
    return std::nullopt;
  }
  std::wstring value(bytes / sizeof(wchar_t), L'\0');
  if (RegQueryValueExW(raw_key, value_name, nullptr, &type, reinterpret_cast<BYTE*>(value.data()),
                       &bytes) != ERROR_SUCCESS) {
    close_key();
    return std::nullopt;
  }
  close_key();
  while (!value.empty() && value.back() == L'\0') value.pop_back();
  return value;
}

std::optional<std::wstring> ReadRegistryDefault(HKEY root, const std::wstring& subkey) {
  return ReadRegistryString(root, subkey, nullptr);
}

bool RegistryKeyExists(HKEY root, const std::wstring& subkey) {
  HKEY key = nullptr;
  const auto status = RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &key);
  if (status == ERROR_SUCCESS) RegCloseKey(key);
  return status == ERROR_SUCCESS;
}

bool IsCurrentBitnessDll(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return false;
  input.seekg(0x3c);
  uint32_t pe_offset = 0;
  input.read(reinterpret_cast<char*>(&pe_offset), sizeof(pe_offset));
  if (!input) return false;
  input.seekg(pe_offset);
  uint32_t signature = 0;
  uint16_t machine = 0;
  input.read(reinterpret_cast<char*>(&signature), sizeof(signature));
  input.read(reinterpret_cast<char*>(&machine), sizeof(machine));
  if (!input || signature != 0x00004550) return false;
#if defined(_WIN64)
  return machine == IMAGE_FILE_MACHINE_AMD64 || machine == IMAGE_FILE_MACHINE_ARM64;
#else
  return machine == IMAGE_FILE_MACHINE_I386;
#endif
}

bool IsLanguageProfileRegistered() {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool uninitialize = SUCCEEDED(init);
  ITfInputProcessorProfiles* profiles = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&profiles));
  if (FAILED(hr) || !profiles) {
    if (uninitialize) CoUninitialize();
    return false;
  }
  IEnumTfLanguageProfiles* enumerator = nullptr;
  hr = profiles->EnumLanguageProfiles(0x0411, &enumerator);
  bool found = false;
  if (SUCCEEDED(hr) && enumerator) {
    TF_LANGUAGEPROFILE profile{};
    ULONG fetched = 0;
    while (enumerator->Next(1, &profile, &fetched) == S_OK) {
      if (IsEqualGUID(profile.clsid, tsf::kTextServiceClsid) &&
          IsEqualGUID(profile.guidProfile, tsf::kTextServiceProfileGuid)) {
        found = true;
        break;
      }
    }
    enumerator->Release();
  }
  profiles->Release();
  if (uninitialize) CoUninitialize();
  return found;
}

bool IsHostRunning() {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return false;
  DWORD current_session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &current_session)) {
    CloseHandle(snapshot);
    return false;
  }
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  bool found = false;
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (_wcsicmp(entry.szExeFile, L"azookey_inference_host.exe") == 0) {
        DWORD process_session = 0;
        if (ProcessIdToSessionId(entry.th32ProcessID, &process_session) &&
            process_session == current_session) {
          found = true;
          break;
        }
      }
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return found;
}

std::string EnvironmentSummary() {
  SYSTEM_INFO system{};
  GetNativeSystemInfo(&system);
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  GlobalMemoryStatusEx(&memory);

  std::ostringstream output;
  RTL_OSVERSIONINFOW version{};
  version.dwOSVersionInfoSize = sizeof(version);
  using RtlGetVersionFunction = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
  const auto ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto rtl_get_version =
      ntdll ? reinterpret_cast<RtlGetVersionFunction>(GetProcAddress(ntdll, "RtlGetVersion"))
            : nullptr;
  output << "os=Windows";
  if (rtl_get_version && rtl_get_version(&version) == 0) {
    output << ' ' << version.dwMajorVersion << '.' << version.dwMinorVersion << '.'
           << version.dwBuildNumber;
  }
  output << '\n';
  output << "architecture=";
  switch (system.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64:
      output << "x64";
      break;
    case PROCESSOR_ARCHITECTURE_ARM64:
      output << "arm64";
      break;
    case PROCESSOR_ARCHITECTURE_INTEL:
      output << "x86";
      break;
    default:
      output << "unknown";
      break;
  }
  output << "\nlogical_processors=" << system.dwNumberOfProcessors;
  if (const auto processor = ReadRegistryString(
          HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
          L"ProcessorNameString")) {
    output << "\nprocessor=" << WideToUtf8(*processor);
  }
  output << "\nram_mb=" << (memory.ullTotalPhys / (1024ULL * 1024ULL)) << "\n";
  bool found_gpu = false;
  for (DWORD index = 0;; ++index) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) break;
    if ((device.StateFlags & DISPLAY_DEVICE_ACTIVE) == 0 ||
        (device.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0 ||
        device.DeviceString[0] == L'\0') {
      continue;
    }
    output << "gpu=" << WideToUtf8(device.DeviceString) << "\n";
    found_gpu = true;
  }
  if (!found_gpu) output << "gpu=unknown\n";
  return output.str();
}

bool IsProcessElevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  TOKEN_ELEVATION elevation{};
  DWORD size = 0;
  const bool elevated =
      GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) &&
      elevation.TokenIsElevated != 0;
  CloseHandle(token);
  return elevated;
}

std::filesystem::path CurrentExecutablePath() {
  std::wstring buffer(32768, L'\0');
  const DWORD length =
      GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) return {};
  buffer.resize(length);
  return std::filesystem::path(std::move(buffer));
}

std::filesystem::path ResolveRepairTipPath(const ProbeResult& result) {
  std::vector<std::filesystem::path> candidates;
  if (!result.tip_path.empty()) candidates.push_back(result.tip_path);
  const auto executable = CurrentExecutablePath();
  if (!executable.empty()) {
    candidates.push_back(executable.parent_path() / "azookey_tsf_tip.dll");
    candidates.push_back(executable.parent_path().parent_path() / "tsf-tip" /
                         "azookey_tsf_tip.dll");
  }
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec) && !ec && IsCurrentBitnessDll(candidate)) {
      return candidate;
    }
  }
  return {};
}

RepairOperationResult RepairRegistration(const ProbeResult& result) {
  if (!IsProcessElevated()) {
    return {RepairStatus::PermissionDenied,
            "Machine-wide COM and TSF registration requires an elevated terminal. Re-run "
            "azookey_diag.exe --repair as administrator, run scripts/register-dev.ps1, or repair "
            "the installed MSIX package."};
  }
  const auto tip_path = ResolveRepairTipPath(result);
  if (tip_path.empty()) {
    return {RepairStatus::Failed,
            "No compatible TIP DLL was found at the registered path or beside azookey_diag.exe. "
            "Run scripts/register-dev.ps1 with -TipDllPath, or repair the installed MSIX package."};
  }

  wchar_t system_directory[MAX_PATH] = {};
  const UINT length = GetSystemDirectoryW(system_directory, ARRAYSIZE(system_directory));
  if (length == 0 || length >= ARRAYSIZE(system_directory)) {
    return {RepairStatus::Failed, "Could not resolve the Windows system directory."};
  }
  const auto regsvr32 = std::filesystem::path(system_directory) / "regsvr32.exe";
  std::wstring command = L"\"" + regsvr32.wstring() + L"\" /s \"" + tip_path.wstring() + L"\"";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(regsvr32.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                      nullptr, nullptr, &startup, &process)) {
    return {RepairStatus::Failed,
            "Failed to start regsvr32.exe: Windows error " + std::to_string(GetLastError())};
  }
  CloseHandle(process.hThread);
  const DWORD wait = WaitForSingleObject(process.hProcess, 60000);
  DWORD exit_code = 1;
  const bool exited = wait == WAIT_OBJECT_0 && GetExitCodeProcess(process.hProcess, &exit_code);
  CloseHandle(process.hProcess);
  if (!exited) {
    return {RepairStatus::Failed,
            "regsvr32.exe did not complete within 60 seconds; verify registration manually."};
  }
  if (exit_code != 0) {
    return {RepairStatus::Failed,
            "regsvr32.exe failed with exit code " + std::to_string(exit_code) +
                "; registration rollback may have removed previously healthy COM or TSF entries. "
                "Run scripts/register-dev.ps1 or repair the installed MSIX package."};
  }
  return {RepairStatus::Succeeded,
          "Machine-wide COM and TSF registration was refreshed. AppContainer ACLs were not "
          "changed; run scripts/register-dev.ps1 before testing UWP or Microsoft Store apps."};
}
#else
bool IsHostRunning() { return false; }
std::string EnvironmentSummary() { return "os=unsupported\n"; }

RepairOperationResult RepairRegistration(const ProbeResult&) {
  return {RepairStatus::Failed, "COM and TSF registration repair is only supported on Windows."};
}
#endif

void ProbeRegistration(Snapshot& snapshot) {
#ifdef _WIN32
  const auto clsid = GuidString(tsf::kTextServiceClsid);
  const auto profile = GuidString(tsf::kTextServiceProfileGuid);
  const std::wstring clsid_key = L"SOFTWARE\\Classes\\CLSID\\" + clsid;
  const std::wstring inproc_key = clsid_key + L"\\InprocServer32";
  const auto registered = ReadRegistryDefault(HKEY_LOCAL_MACHINE, inproc_key);
  const auto threading_model =
      ReadRegistryString(HKEY_LOCAL_MACHINE, inproc_key, L"ThreadingModel");
  const auto display_name = ReadRegistryDefault(HKEY_LOCAL_MACHINE, clsid_key);
  snapshot.tip_path_registered = registered && !registered->empty();
  if (registered) {
    snapshot.tip_path = core::PathToUtf8(std::filesystem::path(*registered));
    std::error_code ec;
    snapshot.tip_path_exists = std::filesystem::is_regular_file(*registered, ec) && !ec;
    snapshot.tip_bitness_matches =
        snapshot.tip_path_exists && IsCurrentBitnessDll(std::filesystem::path(*registered));
  }
  const std::wstring profile_key =
      L"SOFTWARE\\Microsoft\\CTF\\TIP\\" + clsid + L"\\LanguageProfile\\0x00000411\\" + profile;
  snapshot.com_registration_matches = snapshot.tip_path_registered && threading_model &&
                                      *threading_model == L"Apartment" &&
                                      (!display_name || *display_name == L"azooKey TSF TIP") &&
                                      RegistryKeyExists(HKEY_LOCAL_MACHINE, profile_key);
  snapshot.com_registration_optional_missing = snapshot.com_registration_matches && !display_name;
  snapshot.language_profile_registered = IsLanguageProfileRegistered();
#endif
}

std::optional<std::string> DiagnosticTraceId() noexcept {
  try {
    return ipc::GenerateTraceId();
  } catch (...) {
    return std::nullopt;
  }
}

void ProbeIpc(Snapshot& snapshot, std::string* host_health_json, std::string* ping_json,
              bool require_matching_responses = false) {
  const auto token = ipc::ReadClientHandshakeToken();
  if (!token) return;
  ipc::NamedPipeClient client;
  if (!client.Connect(ipc::DefaultPipeName(), kConnectTimeoutMs)) return;

  ipc::HandshakeRequest handshake;
  handshake.tip_version = "azookey-diag/1";
  handshake.protocol_version = 1;
  handshake.capabilities = {"ping", "query_diagnostics"};
  handshake.client_id = "azookey-diag-" + std::to_string(
#ifdef _WIN32
                                              GetCurrentProcessId()
#else
                                              0
#endif
                                          );
  handshake.handshake_token = *token;
  ipc::Envelope request;
  request.request_id = 1;
  const auto handshake_trace_id = DiagnosticTraceId();
  if (!handshake_trace_id) return;
  request.trace_id = *handshake_trace_id;
  request.type = ipc::MessageType::Handshake;
  request.payload_json = ipc::BuildHandshakeRequest(handshake);
  const auto matches_request = [&](const ipc::Envelope& response) {
    return !require_matching_responses ||
           (response.type == request.type && response.request_id == request.request_id &&
            response.version == request.version);
  };
  if (!client.Send(request)) return;
  const auto response = client.ReceiveWithTimeout(kHandshakeTimeoutMs);
  const auto payload = response && matches_request(*response)
                           ? ipc::ParseHandshakeResponse(response->payload_json)
                           : std::nullopt;
  if (!payload || !payload->accepted) return;
  snapshot.handshake_ok = true;

  const auto ping_started = std::chrono::steady_clock::now();
  ipc::PingPayload ping;
  ping.nonce = NowMs();
  ping.t_ms = NowMs();
  request.request_id = 2;
  const auto ping_trace_id = DiagnosticTraceId();
  if (!ping_trace_id) return;
  request.trace_id = *ping_trace_id;
  request.type = ipc::MessageType::Ping;
  request.payload_json = ipc::BuildPing(ping);
  if (client.Send(request)) {
    const auto ping_response = client.ReceiveWithTimeout(kPingTimeoutMs);
    const auto parsed = ping_response ? ipc::ParsePing(ping_response->payload_json) : std::nullopt;
    if (parsed && parsed->nonce == ping.nonce) {
      snapshot.ping_responded = true;
      snapshot.ping_rtt_ms =
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - ping_started)
                                    .count());
      if (ping_json) {
        j::Object output;
        output.emplace("nonce", j::Value(parsed->nonce));
        output.emplace("rtt_ms", j::Value(snapshot.ping_rtt_ms));
        output.emplace("status", j::Value("ok"));
        *ping_json = JsonObject(std::move(output));
      }
    }
  }

  request.request_id = 3;
  const auto diagnostics_trace_id = DiagnosticTraceId();
  if (!diagnostics_trace_id) return;
  request.trace_id = *diagnostics_trace_id;
  request.type = ipc::MessageType::QueryDiagnostics;
  request.payload_json = "{}";
  if (!client.Send(request)) return;
  const auto diagnostics_response = client.ReceiveWithTimeout(kDiagnosticsTimeoutMs);
  if (!diagnostics_response || !matches_request(*diagnostics_response)) return;
  const auto diagnostics = ipc::ParseQueryDiagnostics(diagnostics_response->payload_json);
  if (diagnostics) {
    snapshot.host_diagnostics = *diagnostics;
    if (host_health_json) *host_health_json = ipc::BuildQueryDiagnostics(*diagnostics);
  }
}

PreflightStatus PreflightStatusFor(std::optional<bool> value) {
  if (!value) return PreflightStatus::Unknown;
  return *value ? PreflightStatus::Ok : PreflightStatus::Ng;
}

const char* PreflightStatusName(PreflightStatus status) {
  switch (status) {
    case PreflightStatus::Ok:
      return "ok";
    case PreflightStatus::Ng:
      return "ng";
    case PreflightStatus::Unknown:
      return "unknown";
  }
  return "unknown";
}

uint32_t Crc32(std::string_view data) {
  uint32_t crc = 0xFFFFFFFFU;
  for (const unsigned char byte : data) {
    crc ^= byte;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return ~crc;
}

void WriteU16(std::ostream& output, uint16_t value) {
  const char bytes[2] = {static_cast<char>(value & 0xFF), static_cast<char>((value >> 8) & 0xFF)};
  output.write(bytes, sizeof(bytes));
}

void WriteU32(std::ostream& output, uint32_t value) {
  const char bytes[4] = {static_cast<char>(value & 0xFF), static_cast<char>((value >> 8) & 0xFF),
                         static_cast<char>((value >> 16) & 0xFF),
                         static_cast<char>((value >> 24) & 0xFF)};
  output.write(bytes, sizeof(bytes));
}

std::pair<uint16_t, uint16_t> CurrentDosDateTime() {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  const int year = std::clamp(local.tm_year + 1900, 1980, 2107);
  const uint16_t date =
      static_cast<uint16_t>(((year - 1980) << 9) | ((local.tm_mon + 1) << 5) | local.tm_mday);
  const uint16_t time =
      static_cast<uint16_t>((local.tm_hour << 11) | (local.tm_min << 5) | (local.tm_sec / 2));
  return {time, date};
}

bool IsRuntimeLogFile(const std::filesystem::path& path) {
  const auto name = core::PathToUtf8(path.filename());
  if (name.rfind("host-", 0) != 0 && name.rfind("tip-", 0) != 0) return false;
  const auto marker = name.rfind(".jsonl");
  if (marker == std::string::npos) return false;
  const auto suffix = std::string_view(name).substr(marker + std::string_view(".jsonl").size());
  if (suffix.empty()) return true;
  if (suffix.front() != '.' || suffix.size() == 1) return false;
  return std::all_of(suffix.begin() + 1, suffix.end(),
                     [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

std::string SanitizeRuntimeLog(std::string_view content) {
  std::istringstream input{std::string(content)};
  std::ostringstream output;
  std::string line;
  while (std::getline(input, line)) {
    const auto value = j::Parse(line);
    if (!value || !value->IsObject()) continue;
    output << RedactFreeText(j::Stringify(RedactValue(*value))) << '\n';
  }
  return output.str();
}

struct RuntimeLogCandidate {
  std::filesystem::path path;
  std::filesystem::file_time_type modified;
};

struct TailReadResult {
  std::string content;
  bool truncated{false};
};

std::optional<TailReadResult> ReadFileTail(const std::filesystem::path& path, uintmax_t max_bytes) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return std::nullopt;
  input.seekg(0, std::ios::end);
  const auto end = input.tellg();
  if (end < 0) return std::nullopt;
  const auto size = static_cast<uintmax_t>(end);
  const auto start = size > max_bytes ? size - max_bytes : 0;
  input.seekg(static_cast<std::streamoff>(start), std::ios::beg);
  if (!input) return std::nullopt;

  std::string content(static_cast<size_t>(size - start), '\0');
  input.read(content.data(), static_cast<std::streamsize>(content.size()));
  content.resize(static_cast<size_t>(input.gcount()));
  if (start != 0) {
    const auto first_newline = content.find('\n');
    if (first_newline == std::string::npos) {
      content.clear();
    } else {
      content.erase(0, first_newline + 1);
    }
  }
  return TailReadResult{std::move(content), start != 0};
}

std::string TakeTailLines(std::string content, size_t max_bytes) {
  if (content.size() <= max_bytes) return content;
  const auto first_newline = content.find('\n', content.size() - max_bytes);
  if (first_newline == std::string::npos) return {};
  return content.substr(first_newline + 1);
}

std::vector<ArchiveEntry> CollectRuntimeLogs(const std::filesystem::path& directory) {
  std::vector<RuntimeLogCandidate> candidates;
  if (directory.empty()) return {};
  std::error_code ec;
  std::filesystem::directory_iterator iterator(directory, ec);
  const auto now = std::filesystem::file_time_type::clock::now();
  for (const auto end = std::filesystem::directory_iterator(); !ec && iterator != end;
       iterator.increment(ec)) {
    const auto& entry = *iterator;
    if (entry.is_symlink(ec) || ec || !entry.is_regular_file(ec) || ec ||
        !IsRuntimeLogFile(entry.path())) {
      ec.clear();
      continue;
    }
    const auto modified = entry.last_write_time(ec);
    if (ec) {
      ec.clear();
      continue;
    }
    if (modified <= now && now - modified > kLogCollectionAge) continue;
    candidates.push_back({entry.path(), modified});
  }
  std::sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
    if (left.modified != right.modified) return left.modified > right.modified;
    return left.path.filename() < right.path.filename();
  });

  std::vector<ArchiveEntry> entries;
  uintmax_t collected_bytes = 0;
  size_t truncated_files = 0;
  size_t omitted_files = 0;
  for (const auto& candidate : candidates) {
    if (collected_bytes >= kMaxCollectedLogBytes) {
      ++omitted_files;
      continue;
    }
    const auto tail = ReadFileTail(candidate.path, kMaxCollectedLogFileBytes);
    if (!tail) {
      ++omitted_files;
      continue;
    }
    auto content = SanitizeRuntimeLog(tail->content);
    bool truncated = tail->truncated;
    if (content.size() > kMaxCollectedLogFileBytes) {
      content = TakeTailLines(std::move(content), static_cast<size_t>(kMaxCollectedLogFileBytes));
      truncated = true;
    }
    const auto remaining = static_cast<size_t>(kMaxCollectedLogBytes - collected_bytes);
    if (content.size() > remaining) {
      content = TakeTailLines(std::move(content), remaining);
      truncated = true;
    }
    if (content.empty()) {
      if (truncated) ++truncated_files;
      ++omitted_files;
      continue;
    }
    collected_bytes += content.size();
    if (truncated) ++truncated_files;
    entries.push_back({"logs/" + core::PathToUtf8(candidate.path.filename()), std::move(content)});
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& left, const auto& right) { return left.name < right.name; });
  if (truncated_files != 0 || omitted_files != 0) {
    std::ostringstream note;
    note << "Runtime log collection is limited to the newest " << kMaxCollectedLogBytes
         << " bytes total and " << kMaxCollectedLogFileBytes << " trailing bytes per file.\n"
         << "Truncated files: " << truncated_files << "\n"
         << "Omitted or unreadable files: " << omitted_files << "\n";
    entries.push_back({"logs/README.txt", note.str()});
  }
  return entries;
}

void CleanupStaleLogProbeFiles(const std::filesystem::path& directory) {
  std::error_code ec;
  std::filesystem::directory_iterator iterator(directory, ec);
  const auto now = std::filesystem::file_time_type::clock::now();
  for (const auto end = std::filesystem::directory_iterator(); !ec && iterator != end;
       iterator.increment(ec)) {
    const auto& entry = *iterator;
    const auto name = core::PathToUtf8(entry.path().filename());
    if (name.rfind(kLogProbePrefix, 0) != 0 || entry.is_symlink(ec) || ec ||
        !entry.is_regular_file(ec) || ec) {
      ec.clear();
      continue;
    }
    const auto modified = entry.last_write_time(ec);
    if (ec) {
      ec.clear();
      continue;
    }
    if (modified <= now && now - modified > kStaleLogProbeAge) {
      std::filesystem::remove(entry.path(), ec);
      ec.clear();
    }
  }
}

}  // namespace

bool ProbeSettingsFile(const std::filesystem::path& path, bool* migration_available) {
  const auto result = ProbeSettings(path);
  if (migration_available) *migration_available = result.migration_available;
  return result.valid;
}

DpapiState ProbeDpapiSettingsJson(std::string_view settings_json,
                                  const learning::ByteCrypto& crypto) {
  const auto settings = j::Parse(settings_json);
  if (ClassifySettings(settings) == SettingsFormat::Invalid) return DpapiState::Unavailable;
  return ProbeDpapiSettings(*settings, crypto);
}

bool ProbeModelPath(const std::filesystem::path& path) { return ValidateModel(path); }

bool ProbeLearningStoreFile(const std::filesystem::path& path, uint64_t* entries,
                            bool* migration_available, bool* legacy_retained) {
  return ProbeLearningStore(path, entries, migration_available, legacy_retained);
}

bool ProbeUserDictionaryFile(const std::filesystem::path& path, uint64_t* entries,
                             uint64_t* skipped_entries) {
  return ProbeUserDictionary(path, entries, skipped_entries);
}

bool EmbeddedSettingsSchemaUsesOnlySupportedKeywords() {
  const auto schema = j::Parse(kSettingsSchemaJson);
  return schema && SchemaUsesOnlySupportedKeywords(*schema);
}

std::filesystem::path RuntimeLogsDirectory() {
  return logging::RuntimeLoggerOptionsFromEnvironment("diagnostics").logs_directory;
}

bool ProbeLogsDirectory(const std::filesystem::path& path) {
  if (path.empty()) return false;
  std::error_code ec;
  if (!std::filesystem::is_directory(path, ec) || ec) return false;
  CleanupStaleLogProbeFiles(path);

  static std::atomic<uint64_t> sequence{0};
  std::filesystem::path probe_path;
  for (int attempt = 0; attempt < 8; ++attempt) {
    probe_path = path / (std::string(kLogProbePrefix) + std::to_string(NowMs()) + "-" +
                         std::to_string(sequence.fetch_add(1)) + ".tmp");
    if (!std::filesystem::exists(probe_path, ec) && !ec) break;
    probe_path.clear();
    ec.clear();
  }
  if (probe_path.empty()) return false;

  std::ofstream output(probe_path, std::ios::binary | std::ios::out | std::ios::trunc);
  if (!output) return false;
  output << "azookey_diag_write_probe\n";
  output.close();
  const bool wrote = output.good();
  ec.clear();
  const bool removed = std::filesystem::remove(probe_path, ec);
  return wrote && removed && !ec;
}

bool RepairLogsDirectory(const std::filesystem::path& path, std::string* error) {
  if (path.empty()) {
    if (error) *error = "runtime logs directory could not be resolved";
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  if (ec) {
    if (error) *error = "failed to create runtime logs directory: " + ec.message();
    return false;
  }
  if (!ProbeLogsDirectory(path)) {
    if (error) *error = "runtime logs directory remains unwritable after creation";
    return false;
  }
  return true;
}

std::string StatusName(Status status) {
  switch (status) {
    case Status::Ok:
      return "ok";
    case Status::Warning:
      return "warning";
    case Status::Error:
      return "error";
  }
  return "error";
}

ForegroundAppInfo ProbeForegroundApp() {
  ForegroundAppInfo info;
#ifdef _WIN32
  const HWND window = GetForegroundWindow();
  if (!window) return info;
  info.has_window = true;

  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  if (pid == 0) return info;
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return info;
  info.process_opened = true;

  USHORT process_machine = IMAGE_FILE_MACHINE_UNKNOWN;
  USHORT native_machine = IMAGE_FILE_MACHINE_UNKNOWN;
  if (IsWow64Process2(process, &process_machine, &native_machine)) {
    std::optional<uint16_t> resolved_machine;
    if (process_machine == IMAGE_FILE_MACHINE_UNKNOWN &&
        native_machine == IMAGE_FILE_MACHINE_ARM64) {
      PROCESS_MACHINE_INFORMATION machine_info{};
      if (GetProcessInformation(process, ProcessMachineTypeInfo, &machine_info,
                                sizeof(machine_info))) {
        resolved_machine = machine_info.ProcessMachine;
      }
    }
    info.architecture =
        ClassifyAppProcessArchitecture(process_machine, native_machine, resolved_machine);
  }

  HANDLE token = nullptr;
  if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
    DWORD is_app_container = 0;
    DWORD bytes = 0;
    if (GetTokenInformation(token, TokenIsAppContainer, &is_app_container,
                            sizeof(is_app_container), &bytes)) {
      info.app_container = is_app_container != 0;
    }
    CloseHandle(token);
  }
  CloseHandle(process);
#endif
  return info;
}

AppProcessArchitecture ClassifyAppProcessArchitecture(uint16_t process_machine,
                                                      uint16_t native_machine,
                                                      std::optional<uint16_t> resolved_machine) {
  const uint16_t machine = process_machine != kProcessMachineUnknown ? process_machine
                           : native_machine == kProcessMachineArm64
                               ? resolved_machine.value_or(kProcessMachineUnknown)
                               : native_machine;
  if (machine == kProcessMachineUnknown) return AppProcessArchitecture::Unknown;
  if (machine == kProcessMachineX86) return AppProcessArchitecture::X86;
  if (machine == kProcessMachineX64) return AppProcessArchitecture::X64;
  return AppProcessArchitecture::Other;
}

AppCompatibilityReason ClassifyAppCompatibility(const ForegroundAppInfo& info) {
  if (!info.has_window) return AppCompatibilityReason::NoForegroundWindow;
  if (!info.process_opened) return AppCompatibilityReason::ProcessUnavailable;
  // Known exclusions take precedence over an unrelated failed probe.
  if (info.architecture == AppProcessArchitecture::X86) return AppCompatibilityReason::X86;
  if (info.app_container == true) return AppCompatibilityReason::AppContainer;
  if (info.architecture == AppProcessArchitecture::Other) {
    return AppCompatibilityReason::UnsupportedArchitecture;
  }
  if (info.architecture == AppProcessArchitecture::Unknown) {
    return AppCompatibilityReason::ArchitectureUnknown;
  }
  if (!info.app_container) return AppCompatibilityReason::ContainerUnknown;
  // A separate CLI process cannot observe the target's TSF context.
  return AppCompatibilityReason::ContextUnverified;
}

std::string_view AppCompatibilityReasonName(AppCompatibilityReason reason) {
  switch (reason) {
    case AppCompatibilityReason::ContextUnverified:
      return "context_unverified";
    case AppCompatibilityReason::NoForegroundWindow:
      return "no_foreground_window";
    case AppCompatibilityReason::ProcessUnavailable:
      return "process_unavailable";
    case AppCompatibilityReason::ArchitectureUnknown:
      return "architecture_unknown";
    case AppCompatibilityReason::ContainerUnknown:
      return "container_unknown";
    case AppCompatibilityReason::X86:
      return "x86";
    case AppCompatibilityReason::UnsupportedArchitecture:
      return "unsupported_architecture";
    case AppCompatibilityReason::AppContainer:
      return "app_container";
  }
  return "context_unverified";
}

std::string RepairStatusName(RepairStatus status) {
  switch (status) {
    case RepairStatus::Succeeded:
      return "succeeded";
    case RepairStatus::Failed:
      return "failed";
    case RepairStatus::NotNeeded:
      return "not_needed";
    case RepairStatus::PermissionDenied:
      return "permission_denied";
  }
  return "failed";
}

Report EvaluateSnapshot(const Snapshot& snapshot, uint64_t timestamp_ms) {
  Report report;
  report.timestamp_ms = timestamp_ms;

  const Status tip_status =
      snapshot.tip_path_registered && snapshot.tip_path_exists && snapshot.tip_bitness_matches
          ? Status::Ok
          : Status::Error;
  AddCheck(report, "D-001", "tip_dll", tip_status,
           tip_status == Status::Ok ? "TIP DLL is present and matches process bitness"
                                    : "TIP DLL is missing or has incompatible bitness",
           {{"path", j::Value(RedactFreeText(snapshot.tip_path))},
            {"registered", j::Value(snapshot.tip_path_registered)},
            {"exists", j::Value(snapshot.tip_path_exists)},
            {"bitness_matches", j::Value(snapshot.tip_bitness_matches)}});

  const auto com_status =
      !snapshot.com_registration_matches
          ? Status::Error
          : (snapshot.com_registration_optional_missing ? Status::Warning : Status::Ok);
  AddCheck(report, "D-002", "com_registration", com_status,
           com_status == Status::Error
               ? "Required COM or profile registration is missing or mismatched"
               : (com_status == Status::Warning ? "Optional COM display name is missing"
                                                : "COM and profile registration match"),
           {{"matches", j::Value(snapshot.com_registration_matches)},
            {"optional_missing", j::Value(snapshot.com_registration_optional_missing)}});

  AddCheck(report, "D-003", "language_profile",
           snapshot.language_profile_registered ? Status::Ok : Status::Error,
           snapshot.language_profile_registered ? "Japanese language profile is registered"
                                                : "Japanese language profile is not registered",
           {{"langid", j::Value("0x0411")},
            {"registered", j::Value(snapshot.language_profile_registered)}});

  AddCheck(report, "D-004", "host_process", snapshot.host_running ? Status::Ok : Status::Error,
           snapshot.host_running ? "Inference Host process is running"
                                 : "Inference Host process is not running",
           {{"running", j::Value(snapshot.host_running)}});

  AddCheck(report, "D-005", "ipc_handshake", snapshot.handshake_ok ? Status::Ok : Status::Error,
           snapshot.handshake_ok ? "IPC handshake is ready" : "IPC handshake failed",
           {{"ready", j::Value(snapshot.handshake_ok)}});

  Status ping_status = Status::Error;
  if (snapshot.ping_responded) {
    ping_status = snapshot.ping_rtt_ms <= 100
                      ? Status::Ok
                      : (snapshot.ping_rtt_ms <= 500 ? Status::Warning : Status::Error);
  }
  AddCheck(report, "D-006", "ipc_ping", ping_status,
           !snapshot.ping_responded
               ? "IPC ping did not respond"
               : (ping_status == Status::Ok ? "IPC ping latency is within threshold"
                                            : "IPC ping latency exceeds the preferred threshold"),
           {{"responded", j::Value(snapshot.ping_responded)},
            {"rtt_ms", j::Value(snapshot.ping_rtt_ms)}});

  Status model_path_status = Status::Ok;
  std::string model_path_message = "Model is disabled";
  if (snapshot.model_enabled) {
    if (snapshot.selected_model_path.empty()) {
      model_path_status = Status::Warning;
      model_path_message = "Model is enabled but no model is selected";
    } else if (!snapshot.selected_model_exists) {
      model_path_status = Status::Error;
      model_path_message = "Configured model path does not exist";
    } else {
      model_path_message = "Configured model path exists";
    }
  }
  AddCheck(report, "D-007", "model_path", model_path_status, model_path_message,
           {{"enabled", j::Value(snapshot.model_enabled)},
            {"selected", j::Value(!snapshot.selected_model_path.empty())},
            {"path", j::Value(RedactFreeText(snapshot.selected_model_path))},
            {"exists", j::Value(snapshot.selected_model_exists)}});

  Status validation_status = Status::Ok;
  std::string validation_message = "Model validation is not applicable";
  bool loaded = false;
  std::string engine;
  if (snapshot.host_diagnostics) {
    engine = snapshot.host_diagnostics->engine;
    loaded = snapshot.host_diagnostics->model_loaded &&
             snapshot.host_diagnostics->loaded_model_path.has_value() &&
             PathsEquivalent(snapshot.selected_model_path,
                             *snapshot.host_diagnostics->loaded_model_path);
  }
  if (snapshot.model_enabled && !snapshot.selected_model_path.empty()) {
    if (!snapshot.selected_model_valid) {
      validation_status = Status::Error;
      validation_message = "Selected model failed format validation";
    } else if (engine == "mock") {
      validation_status = Status::Warning;
      validation_message = "Selected model is valid but the effective runtime is mock";
      loaded = false;
    } else if (!loaded) {
      validation_status = Status::Warning;
      validation_message = "Selected model is valid but is not loaded";
    } else {
      validation_message = "Selected model is valid and loaded";
    }
  }
  j::Object validation_details{{"valid", j::Value(snapshot.selected_model_valid)},
                               {"loaded", j::Value(loaded)},
                               {"engine", j::Value(engine)}};
  if (snapshot.host_diagnostics && snapshot.host_diagnostics->prompt_format) {
    validation_details.emplace("prompt_format",
                               j::Value(*snapshot.host_diagnostics->prompt_format));
  }
  if (snapshot.host_diagnostics && snapshot.host_diagnostics->backend_selection) {
    const auto& selection = *snapshot.host_diagnostics->backend_selection;
    validation_details.emplace(
        "backend_selection",
        j::Value(j::Object{{"source", j::Value(selection.source)},
                           {"auto_backend", j::Value(selection.auto_backend)},
                           {"reason", j::Value(selection.reason)},
                           {"adapters_known", j::Value(selection.adapters_known)},
                           {"hw_gpu_count", j::Value(selection.hw_gpu_count)},
                           {"hw_ml_only_count", j::Value(selection.hw_ml_only_count)},
                           {"vulkan_loader", j::Value(selection.vulkan_loader)},
                           {"cuda_runtime", j::Value(selection.cuda_runtime)},
                           {"os_build", j::Value(static_cast<uint64_t>(selection.os_build))},
                           {"winml_os_eligible", j::Value(selection.winml_os_eligible)},
                           {"on_battery", j::Value(selection.on_battery)}}));
  }
  AddCheck(report, "D-008", "model_validation", validation_status, validation_message,
           std::move(validation_details));

  std::string fallback_state = snapshot.model_enabled ? "degraded_simple" : "healthy";
  if (snapshot.host_diagnostics) fallback_state = snapshot.host_diagnostics->fallback_state;
  Status fallback_status = Status::Ok;
  if (fallback_state == "safe_mode") {
    fallback_status = Status::Error;
  } else if (snapshot.model_enabled &&
             (fallback_state == "degraded_simple" || fallback_state == "degraded_model")) {
    fallback_status = Status::Warning;
  }
  AddCheck(report, "D-009", "fallback_state", fallback_status,
           fallback_status == Status::Ok
               ? "Runtime fallback state is healthy or intentionally disabled"
               : (fallback_status == Status::Warning ? "Runtime is operating in degraded mode"
                                                     : "Runtime is in safe mode"),
           {{"state", j::Value(fallback_state)}});

  // The Host reports a typo v2 store it rebuilt from a corrupt file at its
  // start; the warning lasts for that run.
  const bool typo_store_rebuilt =
      snapshot.host_diagnostics && snapshot.host_diagnostics->typo_store_rebuilt;
  const auto learning_status =
      !snapshot.learning_store_valid
          ? Status::Error
          : (snapshot.learning_store_migration_available ||
                     snapshot.learning_store_legacy_retained || typo_store_rebuilt
                 ? Status::Warning
                 : Status::Ok);
  j::Object learning_details{
      {"entries", j::Value(snapshot.learning_entries)},
      {"legacy_retained", j::Value(snapshot.learning_store_legacy_retained)}};
  if (typo_store_rebuilt) learning_details.emplace("typo_store_rebuilt", j::Value(true));
  AddCheck(report, "D-010", "learning_store", learning_status,
           learning_status == Status::Error
               ? "Learning store is unreadable or corrupt"
               : (snapshot.learning_store_legacy_retained
                      ? "Legacy learning store cleanup is pending"
                      : (snapshot.learning_store_migration_available
                             ? "Legacy learning store can be migrated"
                             : (typo_store_rebuilt
                                    ? "Typo learning store was rebuilt from a corrupt file"
                                    : "Learning store is readable"))),
           std::move(learning_details));

  AddCheck(report, "D-011", "user_dictionary",
           snapshot.user_dict_valid ? Status::Ok : Status::Error,
           snapshot.user_dict_valid ? "User dictionary is readable"
                                    : "User dictionary is unreadable or corrupt",
           {{"entries", j::Value(snapshot.user_dict_entries)},
            {"skipped_entries", j::Value(snapshot.user_dict_skipped_entries)}});

  const auto settings_status = !snapshot.settings_valid                ? Status::Error
                               : snapshot.settings_migration_available ? Status::Warning
                                                                       : Status::Ok;
  j::Object settings_details{{"missing", j::Value(snapshot.settings_missing)},
                             {"valid", j::Value(snapshot.settings_valid)}};
  if (settings_status == Status::Warning) settings_details.emplace("legacy_format", j::Value(true));
  AddCheck(report, "D-012", "settings", settings_status,
           settings_status == Status::Error ? "Settings failed schema validation"
           : settings_status == Status::Warning
               ? "Settings hold a retired key; saving a change in the settings app removes it"
           : snapshot.settings_missing ? "Settings file is absent; defaults apply"
                                       : "Settings conform to the embedded schema",
           std::move(settings_details));

  AddCheck(report, "D-013", "logs", snapshot.logs_directory_writable ? Status::Ok : Status::Error,
           snapshot.logs_directory_writable ? "Runtime logs directory is writable"
                                            : "Runtime logs directory is missing or not writable",
           {{"writable", j::Value(snapshot.logs_directory_writable)}});

  Status dpapi_status = Status::Ok;
  const char* dpapi_state = "not_required";
  const char* dpapi_message = "No effective OpenAI backend requires an API key";
  switch (snapshot.dpapi_state) {
    case DpapiState::NotRequired:
      break;
    case DpapiState::MissingKey:
      dpapi_status = Status::Warning;
      dpapi_state = "missing_key";
      dpapi_message = "OpenAI is selected but the API key is not configured";
      break;
    case DpapiState::Plaintext:
      dpapi_state = "plaintext";
      dpapi_message = "OpenAI API key is configured in the legacy plaintext format";
      break;
    case DpapiState::Decrypted:
      dpapi_state = "decrypted";
      dpapi_message = "OpenAI API key can be decrypted for this user";
      break;
    case DpapiState::DecryptFailed:
      dpapi_status = Status::Error;
      dpapi_state = "decrypt_failed";
      dpapi_message = "OpenAI API key cannot be decrypted; re-enter the key";
      break;
    case DpapiState::Unavailable:
      dpapi_status = Status::Warning;
      dpapi_state = "unavailable";
      dpapi_message = "OpenAI API key check is unavailable";
      break;
  }
  AddCheck(report, "D-014", "dpapi", dpapi_status, dpapi_message,
           {{"state", j::Value(dpapi_state)}});

  const auto compatibility = ClassifyAppCompatibility(snapshot.foreground_app);
  const bool unsupported = compatibility == AppCompatibilityReason::X86 ||
                           compatibility == AppCompatibilityReason::UnsupportedArchitecture ||
                           compatibility == AppCompatibilityReason::AppContainer;
  AddCheck(report, "D-015", "app_compatibility",
           unsupported ? Status::Error : Status::Warning,
           unsupported ? "Foreground app is outside the supported input scope"
                       : "Foreground app TSF context has not been verified",
           {{"reason", j::Value(std::string(AppCompatibilityReasonName(compatibility)))}});

  return report;
}

namespace {

j::Object ReportJsonObject(const Report& report) {
  j::Array checks;
  checks.reserve(report.checks.size());
  for (const auto& check : report.checks) {
    j::Object item;
    item.emplace("id", j::Value(check.id));
    item.emplace("name", j::Value(check.name));
    item.emplace("status", j::Value(StatusName(check.status)));
    item.emplace("message", j::Value(check.message));
    const auto details = j::Parse(check.details_json);
    item.emplace("details", details.value_or(j::Value(j::Object{})));
    checks.emplace_back(j::Value(std::move(item)));
  }
  j::Object root;
  root.emplace("checks", j::Value(std::move(checks)));
  root.emplace("status", j::Value(StatusName(report.status)));
  root.emplace("timestamp_ms", j::Value(report.timestamp_ms));
  return root;
}

}  // namespace

std::string SerializeReport(const Report& report) {
  return j::Stringify(j::Value(ReportJsonObject(report)));
}

PreflightReport EvaluatePreflight(const PreflightSnapshot& snapshot, uint64_t timestamp_ms) {
  PreflightReport report;
  report.timestamp_ms = timestamp_ms;
  report.foreground_window = snapshot.foreground_window;
  if (snapshot.foreground_window) {
    report.tip_active = PreflightStatusFor(snapshot.tip_active);
    if (snapshot.imm_open_result) {
      report.ime_open = PreflightStatusFor(*snapshot.imm_open_result != 0);
    }
    report.tip_log_enabled = PreflightStatusFor(snapshot.tip_log_enabled);
  }
  report.cli_log_enabled = PreflightStatusFor(snapshot.cli_log_enabled);

  // QueryDiagnostics has no typed authentication error, only this fixed last_error text.
  if (snapshot.host_diagnostics && snapshot.host_diagnostics->last_error != "not authenticated") {
    const auto& host = *snapshot.host_diagnostics;
    if (host.fallback_state == "healthy") {
      report.host_status = PreflightStatus::Ok;
      report.fallback_state = host.fallback_state;
    } else if (host.fallback_state == "degraded_simple" ||
               host.fallback_state == "degraded_model" || host.fallback_state == "safe_mode") {
      report.host_status = PreflightStatus::Ng;
      report.fallback_state = host.fallback_state;
    }
    if (report.fallback_state) report.model_loaded = host.model_loaded;
  }

  const std::array required{report.tip_active, report.ime_open, report.host_status};
  if (std::find(required.begin(), required.end(), PreflightStatus::Ng) != required.end()) {
    report.status = PreflightStatus::Ng;
  } else if (std::all_of(required.begin(), required.end(),
                         [](PreflightStatus status) { return status == PreflightStatus::Ok; })) {
    report.status = PreflightStatus::Ok;
  }
  return report;
}

PreflightReport ProbePreflight() {
  PreflightSnapshot snapshot;
  const auto timestamp_ms = NowMs();
#ifdef _WIN32
  const HWND foreground_window = GetForegroundWindow();
  snapshot.foreground_window = foreground_window != nullptr;
  if (foreground_window) {
    const HWND ime_window = ImmGetDefaultIMEWnd(foreground_window);
    // IMC_GETOPENSTATUS is not defined by the desktop SDK's imm.h.
    constexpr WPARAM kImcGetOpenStatus = 0x0005;
    constexpr UINT kImeOpenTimeoutMs = 100;
    DWORD_PTR result = 0;
    if (ime_window && SendMessageTimeoutW(ime_window, WM_IME_CONTROL, kImcGetOpenStatus, 0,
                                          SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT,
                                          kImeOpenTimeoutMs, &result) != 0) {
      snapshot.imm_open_result = result;
    }
  }
  wchar_t log_value[2]{};
  snapshot.cli_log_enabled =
      GetEnvironmentVariableW(L"AZOOKEY_LOG", log_value, 2) == 1 && log_value[0] == L'1';
#else
  const char* log_value = std::getenv("AZOOKEY_LOG");
  snapshot.cli_log_enabled = log_value && std::string_view(log_value) == "1";
#endif
  // The target's TSF thread manager and process environment are outside this process.
  Snapshot ipc_snapshot;
  ProbeIpc(ipc_snapshot, nullptr, nullptr, /*require_matching_responses=*/true);
  snapshot.host_diagnostics = std::move(ipc_snapshot.host_diagnostics);
  return EvaluatePreflight(snapshot, timestamp_ms);
}

std::string SerializePreflightReport(const PreflightReport& report) {
  return JsonObject({
      {"status", j::Value(PreflightStatusName(report.status))},
      {"timestamp_ms", j::Value(report.timestamp_ms)},
      {"foreground_window", j::Value(report.foreground_window)},
      {"tip_active", j::Value(PreflightStatusName(report.tip_active))},
      {"ime_open", j::Value(PreflightStatusName(report.ime_open))},
      {"tip_log_enabled", j::Value(PreflightStatusName(report.tip_log_enabled))},
      {"cli_log_enabled", j::Value(PreflightStatusName(report.cli_log_enabled))},
      {"host",
       j::Value(j::Object{
           {"status", j::Value(PreflightStatusName(report.host_status))},
           {"fallback_state",
            report.fallback_state ? j::Value(*report.fallback_state) : j::Value()},
           {"model_loaded", report.model_loaded ? j::Value(*report.model_loaded) : j::Value()},
       })},
  });
}

ProbeResult ProbeSystem() {
  ProbeResult result;
  Snapshot snapshot;
  snapshot.foreground_app = ProbeForegroundApp();
  ProbeRegistration(snapshot);
  result.tip_path = snapshot.tip_path;
  snapshot.host_running = IsHostRunning();
  result.logs_directory = RuntimeLogsDirectory();
  snapshot.logs_directory_writable = ProbeLogsDirectory(result.logs_directory);

  host::UserDataPathInputs inputs;
  inputs.local_app_data = host::GetPlatformLocalAppData();
  if (inputs.local_app_data) {
    result.crashes_directory = *inputs.local_app_data / "azooKey" / "crashes";
  }
  const auto paths = host::ResolveUserDataPaths(inputs);
  if (paths) {
    result.settings_path = paths->settings_path;
    const auto settings = ProbeSettings(paths->settings_path);
    snapshot.settings_valid = settings.valid;
    snapshot.settings_missing = settings.missing;
    snapshot.settings_migration_available = settings.migration_available;
    snapshot.dpapi_state = settings.dpapi_state;
    snapshot.model_enabled = settings.model_enabled;
    snapshot.selected_model_path = settings.selected_path;
    const auto model_path = ExpandEnvironmentPath(settings.selected_path);
    std::error_code ec;
    snapshot.selected_model_exists =
        !model_path.empty() && std::filesystem::exists(model_path, ec) && !ec;
    snapshot.selected_model_valid = snapshot.selected_model_exists && ValidateModel(model_path);
    snapshot.learning_store_valid = ProbeLearningStore(
        paths->learning_path, &snapshot.learning_entries,
        &snapshot.learning_store_migration_available, &snapshot.learning_store_legacy_retained);
    snapshot.user_dict_valid = ProbeUserDictionary(
        paths->user_dict_path, &snapshot.user_dict_entries, &snapshot.user_dict_skipped_entries);
  } else {
    snapshot.settings_valid = false;
    snapshot.settings_missing = false;
    snapshot.dpapi_state = DpapiState::Unavailable;
    snapshot.learning_store_valid = false;
    snapshot.user_dict_valid = false;
  }

  ProbeIpc(snapshot, &result.host_health_json, &result.ipc_ping_json);
  result.report = EvaluateSnapshot(snapshot, NowMs());
  return result;
}

RepairReport RepairSystem(const RepairHooks& hooks) {
  RepairReport repair_report;
  ProbeResult before;
  try {
    if (!hooks.probe_system) throw std::runtime_error("probe hook is missing");
    before = hooks.probe_system();
  } catch (const std::exception& error) {
    repair_report.probe_failed = true;
    repair_report.report.status = Status::Error;
    repair_report.report.timestamp_ms = NowMs();
    for (const auto id : {"D-001", "D-002", "D-003", "D-013"}) {
      repair_report.repairs.push_back(
          {id, RepairStatus::Failed, Status::Error, std::nullopt,
           "Initial diagnostic probe failed: " + std::string(error.what())});
    }
    return repair_report;
  } catch (...) {
    repair_report.probe_failed = true;
    repair_report.report.status = Status::Error;
    repair_report.report.timestamp_ms = NowMs();
    for (const auto id : {"D-001", "D-002", "D-003", "D-013"}) {
      repair_report.repairs.push_back({id, RepairStatus::Failed, Status::Error, std::nullopt,
                                       "Initial diagnostic probe failed."});
    }
    return repair_report;
  }

  const bool registration_needed = RepairRequired("D-001", CheckStatus(before.report, "D-001")) ||
                                   RepairRequired("D-002", CheckStatus(before.report, "D-002")) ||
                                   RepairRequired("D-003", CheckStatus(before.report, "D-003"));
  const bool logs_repair_needed = RepairRequired("D-013", CheckStatus(before.report, "D-013"));

  RepairOperationResult registration{RepairStatus::NotNeeded,
                                     "COM and TSF registration is already healthy."};
  if (registration_needed) {
    try {
      registration =
          hooks.repair_registration
              ? hooks.repair_registration(before)
              : RepairOperationResult{RepairStatus::Failed, "Registration repair hook is missing."};
    } catch (const std::exception& error) {
      registration = {RepairStatus::Failed,
                      "Registration repair failed: " + std::string(error.what())};
    } catch (...) {
      registration = {RepairStatus::Failed, "Registration repair failed unexpectedly."};
    }
  }

  RepairOperationResult logs{RepairStatus::NotNeeded,
                             "Runtime logs directory is already writable."};
  if (logs_repair_needed) {
    try {
      logs = hooks.repair_logs_directory
                 ? hooks.repair_logs_directory(before.logs_directory)
                 : RepairOperationResult{RepairStatus::Failed,
                                         "Logs directory repair hook is missing."};
    } catch (const std::exception& error) {
      logs = {RepairStatus::Failed,
              "Runtime logs directory repair failed: " + std::string(error.what())};
    } catch (...) {
      logs = {RepairStatus::Failed, "Runtime logs directory repair failed unexpectedly."};
    }
  }

  ProbeResult after = before;
  bool post_probe_failed = false;
  try {
    after = hooks.probe_system();
  } catch (...) {
    post_probe_failed = true;
  }
  repair_report.probe_failed = post_probe_failed;
  repair_report.report = after.report;

  const auto add_result = [&](std::string id, const RepairOperationResult& operation) {
    const Status before_status = CheckStatus(before.report, id);
    const bool needed = RepairRequired(id, before_status);
    if (post_probe_failed) {
      repair_report.repairs.push_back(
          {std::move(id), needed ? RepairStatus::Failed : RepairStatus::NotNeeded, before_status,
           std::nullopt,
           needed ? "The post-repair diagnostic probe failed; repair could not be verified."
                  : "No repair was required before the post-repair probe failed."});
      return;
    }
    const Status after_status = CheckStatus(after.report, id);
    if (!needed) {
      if (!RepairRequired(id, after_status)) {
        repair_report.repairs.push_back({std::move(id), RepairStatus::NotNeeded, before_status,
                                         after_status, "No repair was required."});
      } else {
        repair_report.repairs.push_back(
            {std::move(id), RepairStatus::Failed, before_status, after_status,
             operation.message + " A previously healthy registration check regressed; rerun "
                                 "scripts/register-dev.ps1 or repair the installed MSIX package."});
      }
      return;
    }
    if (operation.status == RepairStatus::PermissionDenied) {
      repair_report.repairs.push_back({std::move(id), RepairStatus::PermissionDenied, before_status,
                                       after_status, operation.message});
      return;
    }
    if (!RepairRequired(id, after_status)) {
      repair_report.repairs.push_back(
          {std::move(id), RepairStatus::Succeeded, before_status, after_status, operation.message});
      return;
    }
    repair_report.repairs.push_back(
        {std::move(id), RepairStatus::Failed, before_status, after_status, operation.message});
  };

  add_result("D-001", registration);
  add_result("D-002", registration);
  add_result("D-003", registration);
  add_result("D-013", logs);
  return repair_report;
}

RepairReport RepairSystem() {
  RepairHooks hooks;
  hooks.probe_system = [] { return ProbeSystem(); };
  hooks.repair_registration = [](const ProbeResult& result) { return RepairRegistration(result); };
  hooks.repair_logs_directory = [](const std::filesystem::path& path) {
    std::string error;
    if (!RepairLogsDirectory(path, &error)) {
      return RepairOperationResult{RepairStatus::Failed, std::move(error)};
    }
    return RepairOperationResult{RepairStatus::Succeeded,
                                 "Runtime logs directory was created and is writable."};
  };
  return RepairSystem(hooks);
}

std::string SerializeRepairReport(const RepairReport& report) {
  j::Object root = ReportJsonObject(report.report);
  root.emplace("probe_failed", j::Value(report.probe_failed));
  j::Array repairs;
  repairs.reserve(report.repairs.size());
  for (const auto& repair : report.repairs) {
    j::Object item;
    item.emplace("after_status", repair.after_status ? j::Value(StatusName(*repair.after_status))
                                                     : j::Value(j::Null{}));
    item.emplace("before_status", j::Value(StatusName(repair.before_status)));
    item.emplace("id", j::Value(repair.id));
    item.emplace("message", j::Value(repair.message));
    item.emplace("status", j::Value(RepairStatusName(repair.status)));
    repairs.emplace_back(j::Value(std::move(item)));
  }
  root.emplace("repairs", j::Value(std::move(repairs)));
  return j::Stringify(j::Value(std::move(root)));
}

bool RepairReportSucceeded(const RepairReport& report) {
  return !report.probe_failed &&
         std::none_of(report.repairs.begin(), report.repairs.end(), [](const RepairResult& repair) {
           return repair.status == RepairStatus::Failed ||
                  repair.status == RepairStatus::PermissionDenied;
         });
}

std::string RedactSettingsJson(std::string_view json) {
  const auto value = j::Parse(json);
  if (!value) return "{}";
  // Without a parsed schema every path is unknown: only numbers and booleans under names the
  // body-field test does not match survive.
  static const auto schema = j::Parse(kSettingsSchemaJson);
  return j::Stringify(RedactSettingsValue(*value, schema ? &*schema : nullptr));
}

std::string RedactFreeText(std::string text) { return core::RedactFreeText(std::move(text)); }

namespace {

std::string BuildCrashSummary(const std::filesystem::path& directory) {
  std::error_code ec;
  if (directory.empty() || !std::filesystem::exists(directory, ec)) {
    return ec ? "Crash dump summary unavailable.\n"
              : "No azooKey crash dump directory was found.\n";
  }
  if (!core::IsSafeCrashDumpDirectory(directory)) return "Crash dump summary unavailable.\n";

  struct Dump {
    std::string name;
    uintmax_t size;
    std::filesystem::file_time_type modified;
  };
  std::vector<Dump> dumps;
  std::filesystem::directory_iterator it(directory, ec), end;
  while (!ec && it != end) {
    const auto path = it->path();
    if (core::IsManagedCrashDumpFile(path)) {
      const auto size = std::filesystem::file_size(path, ec);
      if (ec) break;
      const auto modified = std::filesystem::last_write_time(path, ec);
      if (ec) break;
      if (core::IsManagedCrashDumpFile(path)) {
        const auto filename = path.filename().u8string();
        dumps.push_back(
            {std::string(reinterpret_cast<const char*>(filename.data()), filename.size()), size,
             modified});
      }
    }
    it.increment(ec);
  }
  if (ec) return "Crash dump summary unavailable.\n";
  if (dumps.empty()) return "No azooKey managed crash dumps were found.\n";

  std::sort(dumps.begin(), dumps.end(),
            [](const Dump& left, const Dump& right) { return left.name < right.name; });
  uintmax_t total_bytes = 0;
  for (const auto& dump : dumps) {
    if (dump.size > std::numeric_limits<uintmax_t>::max() - total_bytes) {
      return "Crash dump summary unavailable.\n";
    }
    total_bytes += dump.size;
  }
  std::ostringstream output;
  output << "Managed crash dumps: " << dumps.size() << "\nTotal size (bytes): " << total_bytes
         << "\n";
  for (const auto& dump : dumps) {
    const auto system_time = std::chrono::system_clock::now() +
                             std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                 dump.modified - std::filesystem::file_time_type::clock::now());
    const auto time = std::chrono::system_clock::to_time_t(system_time);
    std::tm utc{};
#ifdef _WIN32
    if (gmtime_s(&utc, &time) != 0) return "Crash dump summary unavailable.\n";
#else
    if (!gmtime_r(&time, &utc)) return "Crash dump summary unavailable.\n";
#endif
    output << dump.name << '\t' << dump.size << '\t' << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ")
           << '\n';
  }
  return output.str();
}

}  // namespace

std::vector<ArchiveEntry> BuildCollectionEntries(const ProbeResult& result) {
  std::vector<ArchiveEntry> entries;
  entries.push_back({"diag.json", RedactFreeText(SerializeReport(result.report))});
  const auto settings = ReadTextFile(result.settings_path);
  entries.push_back(
      {"settings.redacted.json", settings ? RedactSettingsJson(*settings) : std::string("{}")});
  entries.push_back({"host-health.json", result.host_health_json.empty()
                                             ? std::string("{\"available\":false}")
                                             : RedactFreeText(result.host_health_json)});
  entries.push_back({"ipc-ping.json", result.ipc_ping_json.empty()
                                          ? std::string("{\"available\":false}")
                                          : result.ipc_ping_json});
  auto logs = CollectRuntimeLogs(result.logs_directory);
  entries.insert(entries.end(), std::make_move_iterator(logs.begin()),
                 std::make_move_iterator(logs.end()));
  entries.push_back({"environment.txt", EnvironmentSummary()});
  entries.push_back({"crash-summary.txt", BuildCrashSummary(result.crashes_directory)});
  return entries;
}

bool WriteZip(const std::filesystem::path& output, const std::vector<ArchiveEntry>& entries,
              std::string* error) {
  struct CentralEntry {
    std::string name;
    uint32_t size{};
    uint32_t crc{};
    uint32_t offset{};
  };
  std::ofstream stream(output, std::ios::binary | std::ios::trunc);
  if (!stream) {
    if (error) *error = "failed to create output ZIP";
    return false;
  }
  const auto fail = [&](std::string_view message) {
    stream.close();
    std::error_code ec;
    std::filesystem::remove(output, ec);
    if (error) *error = std::string(message);
    return false;
  };
  const auto [dos_time, dos_date] = CurrentDosDateTime();
  std::vector<CentralEntry> central;
  central.reserve(entries.size());
  for (const auto& entry : entries) {
    if (entry.name.empty() || entry.name.find("..") != std::string::npos ||
        entry.name.find('\\') != std::string::npos ||
        entry.name.size() > std::numeric_limits<uint16_t>::max() ||
        entry.content.size() > std::numeric_limits<uint32_t>::max()) {
      return fail("invalid ZIP entry");
    }
    const auto offset = stream.tellp();
    if (offset < 0 || static_cast<uint64_t>(offset) > std::numeric_limits<uint32_t>::max()) {
      return fail("diagnostic ZIP is too large");
    }
    CentralEntry item{entry.name, static_cast<uint32_t>(entry.content.size()), Crc32(entry.content),
                      static_cast<uint32_t>(offset)};
    WriteU32(stream, 0x04034B50);
    WriteU16(stream, 20);
    WriteU16(stream, 0x0800);
    WriteU16(stream, 0);
    WriteU16(stream, dos_time);
    WriteU16(stream, dos_date);
    WriteU32(stream, item.crc);
    WriteU32(stream, item.size);
    WriteU32(stream, item.size);
    WriteU16(stream, static_cast<uint16_t>(entry.name.size()));
    WriteU16(stream, 0);
    stream.write(entry.name.data(), static_cast<std::streamsize>(entry.name.size()));
    stream.write(entry.content.data(), static_cast<std::streamsize>(entry.content.size()));
    central.push_back(std::move(item));
  }
  const auto central_offset_raw = stream.tellp();
  if (central_offset_raw < 0 ||
      static_cast<uint64_t>(central_offset_raw) > std::numeric_limits<uint32_t>::max()) {
    return fail("diagnostic ZIP is too large");
  }
  const uint32_t central_offset = static_cast<uint32_t>(central_offset_raw);
  for (const auto& item : central) {
    WriteU32(stream, 0x02014B50);
    WriteU16(stream, 20);
    WriteU16(stream, 20);
    WriteU16(stream, 0x0800);
    WriteU16(stream, 0);
    WriteU16(stream, dos_time);
    WriteU16(stream, dos_date);
    WriteU32(stream, item.crc);
    WriteU32(stream, item.size);
    WriteU32(stream, item.size);
    WriteU16(stream, static_cast<uint16_t>(item.name.size()));
    WriteU16(stream, 0);
    WriteU16(stream, 0);
    WriteU16(stream, 0);
    WriteU16(stream, 0);
    WriteU32(stream, 0);
    WriteU32(stream, item.offset);
    stream.write(item.name.data(), static_cast<std::streamsize>(item.name.size()));
  }
  const auto central_end_raw = stream.tellp();
  if (central_end_raw < 0 ||
      static_cast<uint64_t>(central_end_raw) > std::numeric_limits<uint32_t>::max() ||
      central.size() > std::numeric_limits<uint16_t>::max()) {
    return fail("diagnostic ZIP is too large");
  }
  const uint32_t central_size = static_cast<uint32_t>(central_end_raw) - central_offset;
  WriteU32(stream, 0x06054B50);
  WriteU16(stream, 0);
  WriteU16(stream, 0);
  WriteU16(stream, static_cast<uint16_t>(central.size()));
  WriteU16(stream, static_cast<uint16_t>(central.size()));
  WriteU32(stream, central_size);
  WriteU32(stream, central_offset);
  WriteU16(stream, 0);
  if (!stream) {
    return fail("failed while writing diagnostic ZIP");
  }
  stream.close();
  if (!stream) return fail("failed while writing diagnostic ZIP");
  return true;
}

}  // namespace azookey::diagnostics
