#include "CliOutput.h"
#include "Diagnostics.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "azookey/core/PlatformPaths.h"
#include "azookey/ipc/HandshakeToken.h"
#include "azookey/ipc/Json.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/UserDictionary.h"
#include "azookey/logging/RuntimeLogger.h"

namespace {

namespace diag = ::azookey::diagnostics;
namespace j = ::azookey::ipc::json;

std::filesystem::path TempPath(const char* name) {
  return std::filesystem::temp_directory_path() / name;
}

std::filesystem::path UniqueTempDirectory(const char* prefix) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    const auto path = std::filesystem::temp_directory_path() /
                      (std::string(prefix) + std::to_string(std::random_device{}()));
    if (std::filesystem::create_directory(path)) return path;
  }
  throw std::runtime_error("unable to create unique diagnostic test directory");
}

class MockDpapiCrypto final : public azookey::learning::ByteCrypto {
 public:
  bool available{true};
  bool decrypt_succeeds{true};
  mutable int decrypt_calls{};

  bool IsAvailable() const override { return available; }
  bool Encrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override {
    return false;
  }
  bool Decrypt(const std::vector<uint8_t>& cipher,
               std::vector<uint8_t>& plain) const override {
    ++decrypt_calls;
    if (cipher != std::vector<uint8_t>({1, 2, 3}) || !decrypt_succeeds) return false;
    plain.assign({'s', 'e', 'c', 'r', 'e', 't', '-', 'b', 'o', 'd', 'y'});
    return true;
  }
};

azookey::ipc::BackendSelectionDiagnostics BackendSelectionFixture() {
  azookey::ipc::BackendSelectionDiagnostics selection;
  selection.source = "settings";
  selection.auto_backend = "vulkan";
  selection.reason = "vulkan_candidate";
  selection.adapters_known = true;
  selection.hw_gpu_count = 2;
  selection.hw_ml_only_count = 1;
  selection.vulkan_loader = true;
  selection.cuda_runtime = false;
  selection.os_build = 26100;
  selection.winml_os_eligible = true;
  selection.on_battery = false;
  return selection;
}

TEST(DiagnosticsTest, PreflightKeepsUnobservedTargetStateUnknown) {
  diag::PreflightSnapshot snapshot;
  snapshot.foreground_window = true;
  snapshot.cli_log_enabled = true;
  snapshot.host_diagnostics.emplace().fallback_state = "healthy";
  EXPECT_EQ(diag::SerializePreflightReport(diag::EvaluatePreflight(snapshot, 42)),
            R"({"cli_log_enabled":"ok","foreground_window":true,)"
            R"("host":{"fallback_state":"healthy","model_loaded":false,"status":"ok"},)"
            R"("ime_open":"unknown","status":"unknown","timestamp_ms":42,)"
            R"("tip_active":"unknown","tip_log_enabled":"unknown"})");

  snapshot.foreground_window = false;
  snapshot.tip_active = true;
  snapshot.imm_open_result = 1;
  snapshot.tip_log_enabled = true;
  const auto report = diag::EvaluatePreflight(snapshot, 42);
  EXPECT_EQ(report.status, diag::PreflightStatus::Unknown);
  EXPECT_EQ(report.tip_active, diag::PreflightStatus::Unknown);
  EXPECT_EQ(report.ime_open, diag::PreflightStatus::Unknown);
  EXPECT_EQ(report.tip_log_enabled, diag::PreflightStatus::Unknown);
}

TEST(DiagnosticsTest, PreflightDistinguishesImeOpenClosedAndQueryFailure) {
  using enum diag::PreflightStatus;
  diag::PreflightSnapshot snapshot;
  snapshot.foreground_window = true;
  EXPECT_EQ(diag::EvaluatePreflight(snapshot, 42).ime_open, Unknown);

  snapshot.imm_open_result = 0;
  const auto closed = diag::EvaluatePreflight(snapshot, 42);
  EXPECT_EQ(closed.ime_open, Ng);
  EXPECT_EQ(closed.status, Ng);

  snapshot.imm_open_result = 1;
  const auto open = diag::EvaluatePreflight(snapshot, 42);
  EXPECT_EQ(open.ime_open, Ok);
  EXPECT_EQ(open.tip_active, Unknown);
  EXPECT_EQ(open.status, Unknown);
}

TEST(DiagnosticsTest, PreflightCombinesTipImeAndHostReadiness) {
  using enum diag::PreflightStatus;
  diag::PreflightSnapshot snapshot;
  snapshot.foreground_window = true;
  snapshot.tip_active = true;
  snapshot.imm_open_result = 1;
  const auto without_host = diag::EvaluatePreflight(snapshot, 42);
  EXPECT_EQ(without_host.status, Unknown);
  EXPECT_EQ(without_host.host_status, Unknown);
  EXPECT_FALSE(without_host.fallback_state.has_value());
  EXPECT_FALSE(without_host.model_loaded.has_value());

  auto& host = snapshot.host_diagnostics.emplace();
  host.fallback_state = "healthy";
  EXPECT_EQ(diag::EvaluatePreflight(snapshot, 42).status, Ok);

  snapshot.imm_open_result = 0;
  EXPECT_EQ(diag::EvaluatePreflight(snapshot, 42).status, Ng);
  snapshot.imm_open_result.reset();
  snapshot.tip_active = false;
  EXPECT_EQ(diag::EvaluatePreflight(snapshot, 42).status, Ng);
  snapshot.tip_active.reset();
  for (const auto* fallback : {"degraded_model", "degraded_simple", "safe_mode"}) {
    host.fallback_state = fallback;
    const auto report = diag::EvaluatePreflight(snapshot, 42);
    EXPECT_EQ(report.host_status, Ng);
    EXPECT_EQ(report.status, Ng);
    EXPECT_EQ(report.model_loaded, false);
  }
}

TEST(DiagnosticsTest, PreflightDoesNotExposeUnrecognizedHostValuesOrFreeText) {
  diag::PreflightSnapshot snapshot;
  auto& host = snapshot.host_diagnostics.emplace();
  host.fallback_state = "unrecognized-state";
  host.last_error = "sample error text";
  host.loaded_model_path = "C:/sample/model.gguf";
  const auto report = diag::EvaluatePreflight(snapshot, 42);
  EXPECT_EQ(report.host_status, diag::PreflightStatus::Unknown);
  EXPECT_EQ(diag::SerializePreflightReport(report),
            R"({"cli_log_enabled":"ng","foreground_window":false,)"
            R"("host":{"fallback_state":null,"model_loaded":null,"status":"unknown"},)"
            R"("ime_open":"unknown","status":"unknown","timestamp_ms":42,)"
            R"("tip_active":"unknown","tip_log_enabled":"unknown"})");

  host.fallback_state = "healthy";
  host.last_error = "not authenticated";
  const auto rejected = diag::EvaluatePreflight(snapshot, 42);
  EXPECT_EQ(rejected.host_status, diag::PreflightStatus::Unknown);
  EXPECT_FALSE(rejected.fallback_state.has_value());
  EXPECT_FALSE(rejected.model_loaded.has_value());
}

TEST(DiagnosticsTest, JsonSchemaSnapshotIsStableAndMockCannotReportLoadedModel) {
  diag::Snapshot snapshot;
  snapshot.tip_path_registered = true;
  snapshot.tip_path_exists = true;
  snapshot.tip_bitness_matches = true;
  snapshot.tip_path = R"(C:\Program Files\azooKey\azookey_tsf_tip.dll)";
  snapshot.com_registration_matches = true;
  snapshot.language_profile_registered = true;
  snapshot.host_running = true;
  snapshot.handshake_ok = true;
  snapshot.ping_responded = true;
  snapshot.ping_rtt_ms = 250;
  snapshot.model_enabled = true;
  snapshot.selected_model_path = R"(C:\Models\model.gguf)";
  snapshot.selected_model_exists = true;
  snapshot.selected_model_valid = true;
  snapshot.settings_valid = true;
  snapshot.settings_missing = false;
  snapshot.learning_store_valid = true;
  snapshot.user_dict_valid = true;
  snapshot.learning_entries = 2;
  snapshot.user_dict_entries = 3;
  snapshot.logs_directory_writable = true;
  snapshot.foreground_app = {true, true, diag::AppProcessArchitecture::X64, false};
  azookey::ipc::QueryDiagnosticsPayload host;
  host.model_loaded = true;
  host.loaded_model_path = snapshot.selected_model_path;
  host.engine = "mock";
  host.backend = "cpu";
  host.rss_mb = 42;
  host.learning_entries = 2;
  host.user_dict_entries = 3;
  host.fallback_state = "degraded_simple";
  snapshot.host_diagnostics = host;

  const auto actual = diag::SerializeReport(diag::EvaluateSnapshot(snapshot, 1780000000000ULL));
  const auto expected = j::Parse(R"json(
{
  "status": "warning",
  "timestamp_ms": 1780000000000,
  "checks": [
    {
      "id": "D-001",
      "name": "tip_dll",
      "status": "ok",
      "message": "TIP DLL is present and matches process bitness",
      "details": {
        "bitness_matches": true,
        "exists": true,
        "path": "C:\\Program Files\\azooKey\\azookey_tsf_tip.dll",
        "registered": true
      }
    },
    {
      "id": "D-002",
      "name": "com_registration",
      "status": "ok",
      "message": "COM and profile registration match",
      "details": {"matches": true, "optional_missing": false}
    },
    {
      "id": "D-003",
      "name": "language_profile",
      "status": "ok",
      "message": "Japanese language profile is registered",
      "details": {"langid": "0x0411", "registered": true}
    },
    {
      "id": "D-004",
      "name": "host_process",
      "status": "ok",
      "message": "Inference Host process is running",
      "details": {"running": true}
    },
    {
      "id": "D-005",
      "name": "ipc_handshake",
      "status": "ok",
      "message": "IPC handshake is ready",
      "details": {"ready": true}
    },
    {
      "id": "D-006",
      "name": "ipc_ping",
      "status": "warning",
      "message": "IPC ping latency exceeds the preferred threshold",
      "details": {"responded": true, "rtt_ms": 250}
    },
    {
      "id": "D-007",
      "name": "model_path",
      "status": "ok",
      "message": "Configured model path exists",
      "details": {
        "enabled": true,
        "exists": true,
        "path": "C:\\Models\\model.gguf",
        "selected": true
      }
    },
    {
      "id": "D-008",
      "name": "model_validation",
      "status": "warning",
      "message": "Selected model is valid but the effective runtime is mock",
      "details": {"engine": "mock", "loaded": false, "valid": true}
    },
    {
      "id": "D-009",
      "name": "fallback_state",
      "status": "warning",
      "message": "Runtime is operating in degraded mode",
      "details": {"state": "degraded_simple"}
    },
    {
      "id": "D-010",
      "name": "learning_store",
      "status": "ok",
      "message": "Learning store is readable",
      "details": {"entries": 2, "legacy_retained": false}
    },
    {
      "id": "D-011",
      "name": "user_dictionary",
      "status": "ok",
      "message": "User dictionary is readable",
      "details": {"entries": 3, "skipped_entries": 0}
    },
    {
      "id": "D-012",
      "name": "settings",
      "status": "ok",
      "message": "Settings conform to the embedded schema",
      "details": {"missing": false, "valid": true}
    },
    {
      "id": "D-013",
      "name": "logs",
      "status": "ok",
      "message": "Runtime logs directory is writable",
      "details": {"writable": true}
    },
    {
      "id": "D-014",
      "name": "dpapi",
      "status": "ok",
      "message": "No effective OpenAI backend requires an API key",
      "details": {"state": "not_required"}
    },
    {
      "id": "D-015",
      "name": "app_compatibility",
      "status": "warning",
      "message": "Foreground app TSF context has not been verified",
      "details": {"reason": "context_unverified"}
    }
  ]
}
)json");
  ASSERT_TRUE(expected.has_value());
  EXPECT_EQ(actual, j::Stringify(*expected));
}

TEST(DiagnosticsTest, BackendSelectionDetailsContainOnlyStartupFacts) {
  diag::Snapshot snapshot;
  azookey::ipc::QueryDiagnosticsPayload host;
  host.engine = "llama_cpp";
  host.backend = "cpu";
  host.fallback_state = "healthy";
  host.backend_selection = BackendSelectionFixture();
  snapshot.host_diagnostics = host;

  const auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto check = std::find_if(report.checks.begin(), report.checks.end(),
                                  [](const auto& item) { return item.id == "D-008"; });
  ASSERT_NE(check, report.checks.end());
  const auto details = j::Parse(check->details_json);
  ASSERT_TRUE(details.has_value());
  EXPECT_EQ(check->status, diag::Status::Ok);
  EXPECT_EQ(details->GetString("engine"), "llama_cpp");
  EXPECT_EQ(details->GetBool("loaded"), false);
  const auto* selection = details->Find("backend_selection");
  ASSERT_NE(selection, nullptr);
  const auto expected = j::Parse(R"({
    "source":"settings","auto_backend":"vulkan","reason":"vulkan_candidate",
    "adapters_known":true,"hw_gpu_count":2,"hw_ml_only_count":1,
    "vulkan_loader":true,"cuda_runtime":false,"os_build":26100,
    "winml_os_eligible":true,"on_battery":false
  })");
  ASSERT_TRUE(expected.has_value());
  // Exact object equality excludes adapter names, IDs, LUIDs and driver strings.
  EXPECT_EQ(j::Stringify(*selection), j::Stringify(*expected));
  EXPECT_EQ(snapshot.host_diagnostics->backend, "cpu");
}

TEST(DiagnosticsTest, LegacyHostResponseOmitsBackendSelectionDetails) {
  diag::Snapshot snapshot;
  snapshot.host_diagnostics = azookey::ipc::ParseQueryDiagnostics(
      R"({"engine":"llama_cpp","backend":"cpu","fallback_state":"healthy"})");
  ASSERT_TRUE(snapshot.host_diagnostics.has_value());
  const auto json = diag::SerializeReport(diag::EvaluateSnapshot(snapshot, 1));
  EXPECT_EQ(json.find("backend_selection"), std::string::npos);
  EXPECT_NE(json.find(R"("engine":"llama_cpp")"), std::string::npos);
}

TEST(DiagnosticsTest, PromptFormatDetailAppearsOnlyWhenHostReportsIt) {
  const auto details_of = [](const std::string& host_json) {
    diag::Snapshot snapshot;
    snapshot.host_diagnostics = azookey::ipc::ParseQueryDiagnostics(host_json);
    EXPECT_TRUE(snapshot.host_diagnostics.has_value());
    const auto report = diag::EvaluateSnapshot(snapshot, 1);
    const auto check = std::find_if(report.checks.begin(), report.checks.end(),
                                    [](const auto& item) { return item.id == "D-008"; });
    EXPECT_NE(check, report.checks.end());
    return j::Parse(check->details_json);
  };
  const auto with_format = details_of(
      R"({"engine":"llama_cpp","backend":"cpu","fallback_state":"healthy",
          "prompt_format":"kanakanji-edge-v1"})");
  ASSERT_TRUE(with_format.has_value());
  EXPECT_EQ(with_format->GetString("prompt_format"), "kanakanji-edge-v1");
  const auto without_format =
      details_of(R"({"engine":"llama_cpp","backend":"cpu","fallback_state":"healthy"})");
  ASSERT_TRUE(without_format.has_value());
  EXPECT_EQ(without_format->Find("prompt_format"), nullptr);
}

TEST(DiagnosticsTest, DpapiRequiresKeyOnlyForEffectiveOpenAiBackends) {
  MockDpapiCrypto crypto;
  const auto probe = [&](std::string_view json) {
    return diag::ProbeDpapiSettingsJson(json, crypto);
  };
  EXPECT_EQ(probe(R"({"aiBackend":"none"})"), diag::DpapiState::NotRequired);
  EXPECT_EQ(probe(R"({"aiBackend":"none","openAiApiKey":"dpapi:AQID"})"),
            diag::DpapiState::NotRequired);
  EXPECT_EQ(probe(R"({"aiBackend":"openai"})"), diag::DpapiState::NotRequired);  // No consent.
  EXPECT_EQ(probe(R"({"privacy":{"externalAiConsent":true},"aiBackend":"openai"})"),
            diag::DpapiState::MissingKey);
  EXPECT_EQ(
      probe(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"openai","openAiApiKey":"legacy-key"})"),
      diag::DpapiState::Plaintext);
  EXPECT_EQ(
      probe(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"none","profilesByApp":{"app.exe":{"aiBackend":"openai"}}})"),
      diag::DpapiState::MissingKey);
  EXPECT_EQ(
      probe(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"none","profilesByApp":{"default":{"aiBackend":"openai"}}})"),
      diag::DpapiState::MissingKey);
  EXPECT_EQ(
      probe(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"none","profilesByApp":{"default":{"aiBackend":"openai","privacyMode":"private"},"app.exe":{"privacyMode":"normal"}}})"),
      diag::DpapiState::MissingKey);
  EXPECT_EQ(
      probe(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"none","profilesByApp":{"app.exe":{"aiBackend":"openai","privacyMode":"private"}}})"),
      diag::DpapiState::NotRequired);
  EXPECT_EQ(
      probe(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"none","profilesByApp":{"app.exe":{"aiBackend":"openai","privacyMode":"secure"}}})"),
      diag::DpapiState::NotRequired);
  EXPECT_EQ(
      probe(
          R"({"aiBackend":"openai","openAiApiKey":"dpapi:AQID","privacy":{"mode":"offline","externalAiConsent":true}})"),
      diag::DpapiState::NotRequired);
  EXPECT_EQ(
      probe(
          R"({"aiBackend":"none","privacy":{"mode":"offline","externalAiConsent":true},"profilesByApp":{"app.exe":{"aiBackend":"openai","privacyMode":"normal"}}})"),
      diag::DpapiState::NotRequired);
  EXPECT_EQ(
      probe(
          R"({"aiBackend":"openai","privacy":{"mode":"custom","externalAiConsent":true,"custom":{"externalAi":false}}})"),
      diag::DpapiState::NotRequired);
  EXPECT_EQ(crypto.decrypt_calls, 0);
}

TEST(DiagnosticsTest, DpapiProbeDistinguishesDecryptionFailureAndUnavailableWithoutLeakingKey) {
  MockDpapiCrypto crypto;
  constexpr std::string_view settings =
      R"({"privacy":{"externalAiConsent":true},"aiBackend":"openai","openAiApiKey":"dpapi:AQID"})";
  EXPECT_EQ(diag::ProbeDpapiSettingsJson(settings, crypto), diag::DpapiState::Decrypted);
  crypto.decrypt_succeeds = false;
  EXPECT_EQ(diag::ProbeDpapiSettingsJson(settings, crypto), diag::DpapiState::DecryptFailed);
  crypto.available = false;
  EXPECT_EQ(diag::ProbeDpapiSettingsJson(settings, crypto), diag::DpapiState::Unavailable);
  EXPECT_EQ(crypto.decrypt_calls, 2);
  EXPECT_EQ(
      diag::ProbeDpapiSettingsJson(
          R"({"privacy":{"externalAiConsent":true},"aiBackend":"openai","openAiApiKey":"dpapi:invalid"})",
          crypto),
      diag::DpapiState::DecryptFailed);
  EXPECT_EQ(diag::ProbeDpapiSettingsJson("{", crypto), diag::DpapiState::Unavailable);

  diag::Snapshot snapshot;
  snapshot.dpapi_state = diag::DpapiState::Decrypted;
  const auto success_report = diag::EvaluateSnapshot(snapshot, 1);
  const auto dpapi_check = [](const diag::Report& report) -> const diag::Check& {
    return *std::find_if(report.checks.begin(), report.checks.end(),
                         [](const diag::Check& check) { return check.id == "D-014"; });
  };
  EXPECT_EQ(dpapi_check(success_report).status, diag::Status::Ok);
  const auto success = diag::SerializeReport(success_report);
  EXPECT_EQ(success.find("secret-body"), std::string::npos);
  EXPECT_NE(success.find(R"("state":"decrypted")"), std::string::npos);
  snapshot.dpapi_state = diag::DpapiState::MissingKey;
  EXPECT_EQ(dpapi_check(diag::EvaluateSnapshot(snapshot, 1)).status, diag::Status::Warning);
  snapshot.dpapi_state = diag::DpapiState::DecryptFailed;
  const auto failure_report = diag::EvaluateSnapshot(snapshot, 1);
  EXPECT_EQ(dpapi_check(failure_report).status, diag::Status::Error);
  const auto failure = diag::SerializeReport(failure_report);
  EXPECT_NE(failure.find(R"("state":"decrypt_failed")"), std::string::npos);
  snapshot.dpapi_state = diag::DpapiState::Unavailable;
  const auto unavailable_report = diag::EvaluateSnapshot(snapshot, 1);
  EXPECT_EQ(dpapi_check(unavailable_report).status, diag::Status::Warning);
  const auto unavailable = diag::SerializeReport(unavailable_report);
  EXPECT_NE(unavailable.find(R"("state":"unavailable")"), std::string::npos);
}

TEST(DiagnosticsTest, AppCompatibilityClassifiesKnownExclusionsAndUnknownContext) {
  diag::ForegroundAppInfo info;
  const auto reason = [&] { return diag::ClassifyAppCompatibility(info); };
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::NoForegroundWindow);
  info.has_window = true;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::ProcessUnavailable);
  info.process_opened = true;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::ArchitectureUnknown);
  info.architecture = diag::AppProcessArchitecture::X86;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::X86);
  info.architecture = diag::AppProcessArchitecture::Other;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::UnsupportedArchitecture);
  info.architecture = diag::AppProcessArchitecture::X64;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::ContainerUnknown);
  info.app_container = true;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::AppContainer);
  info.app_container = false;
  EXPECT_EQ(reason(), diag::AppCompatibilityReason::ContextUnverified);
}

TEST(DiagnosticsTest, AppCompatibilityDistinguishesX64EmulationFromArm64Native) {
  constexpr auto unknown = diag::kProcessMachineUnknown;
  constexpr auto arm64 = diag::kProcessMachineArm64;
  const auto classify = [](uint16_t process, uint16_t native, std::optional<uint16_t> resolved) {
    return diag::ClassifyAppProcessArchitecture(process, native, resolved);
  };
  EXPECT_EQ(classify(diag::kProcessMachineX86, arm64, std::nullopt),
            diag::AppProcessArchitecture::X86);
  EXPECT_EQ(classify(unknown, diag::kProcessMachineX64, std::nullopt),
            diag::AppProcessArchitecture::X64);
  EXPECT_EQ(classify(unknown, arm64, diag::kProcessMachineX64), diag::AppProcessArchitecture::X64);
  EXPECT_EQ(classify(unknown, arm64, arm64), diag::AppProcessArchitecture::Other);
  EXPECT_EQ(classify(unknown, arm64, std::nullopt), diag::AppProcessArchitecture::Unknown);

  diag::ForegroundAppInfo info{true, true, classify(unknown, arm64, diag::kProcessMachineX64),
                               false};
  EXPECT_EQ(diag::ClassifyAppCompatibility(info), diag::AppCompatibilityReason::ContextUnverified);
  info.architecture = classify(unknown, arm64, arm64);
  EXPECT_EQ(diag::ClassifyAppCompatibility(info),
            diag::AppCompatibilityReason::UnsupportedArchitecture);
  info.architecture = classify(unknown, arm64, std::nullopt);
  EXPECT_EQ(diag::ClassifyAppCompatibility(info),
            diag::AppCompatibilityReason::ArchitectureUnknown);

  diag::Snapshot snapshot;
  snapshot.foreground_app = info;
  const auto d015 = [&] { return diag::EvaluateSnapshot(snapshot, 1).checks.back(); };
  EXPECT_EQ(d015().status, diag::Status::Warning);
  snapshot.foreground_app.architecture = classify(unknown, arm64, diag::kProcessMachineX64);
  EXPECT_EQ(d015().status, diag::Status::Warning);
  snapshot.foreground_app.architecture = classify(unknown, arm64, arm64);
  EXPECT_EQ(d015().status, diag::Status::Error);
}

TEST(DiagnosticsTest, AppCompatibilityJsonUsesStableReasonWithoutWindowText) {
  diag::Snapshot snapshot;
  snapshot.foreground_app = {true, true, diag::AppProcessArchitecture::X86, false};
  const auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto& check = report.checks.back();
  EXPECT_EQ(check.id, "D-015");
  EXPECT_EQ(check.status, diag::Status::Error);
  EXPECT_EQ(diag::AppCompatibilityReasonName(diag::ClassifyAppCompatibility(snapshot.foreground_app)),
            "x86");
  const auto json = diag::SerializeReport(report);
  EXPECT_NE(json.find(R"("reason":"x86")"), std::string::npos);
  EXPECT_EQ(json.find("window_title"), std::string::npos);
  EXPECT_EQ(json.find("process_name"), std::string::npos);

  snapshot.foreground_app = {true, true, diag::AppProcessArchitecture::X64, true};
  const auto container_report = diag::EvaluateSnapshot(snapshot, 1);
  EXPECT_EQ(container_report.checks.back().status, diag::Status::Error);
  EXPECT_NE(diag::SerializeReport(container_report).find(R"("reason":"app_container")"),
            std::string::npos);

  snapshot.foreground_app.app_container = false;
  const auto unverified_report = diag::EvaluateSnapshot(snapshot, 1);
  EXPECT_EQ(unverified_report.checks.back().status, diag::Status::Warning);
  EXPECT_NE(diag::SerializeReport(unverified_report).find(R"("reason":"context_unverified")"),
            std::string::npos);
}

TEST(DiagnosticsTest, CollectionSnapshotExcludesSensitiveBodies) {
  const auto settings_path = TempPath("azookey-diag-settings-redaction.json");
  const auto logs_directory = TempPath("azookey-diag-runtime-logs");
  std::error_code ec;
  std::filesystem::remove_all(logs_directory, ec);
  ASSERT_TRUE(std::filesystem::create_directories(logs_directory));
  {
    std::ofstream output(settings_path);
    output << R"({"openAiApiKey":"sk-secret","promptPrefixByApp":{"app":"private prompt"},)"
              R"("model":{"enabled":true,"selectedPath":"C:/Users/alice/model.gguf"}})";
  }
  diag::ProbeResult result;
  result.settings_path = settings_path;
  result.logs_directory = logs_directory;
  diag::Snapshot snapshot;
  azookey::ipc::QueryDiagnosticsPayload host;
  host.engine = "llama_cpp";
  host.backend = "cpu";
  host.fallback_state = "healthy";
  host.backend_selection = BackendSelectionFixture();
  host.last_error = R"(Bearer private-token at D:\Users\bob\model.gguf)";
  snapshot.host_diagnostics = host;
  result.report = diag::EvaluateSnapshot(snapshot, 1);
  result.report.checks.push_back(
      {"D-001", "tip_dll", diag::Status::Ok, "ok", R"({"token":"sk-diagnostic"})"});
  result.host_health_json = azookey::ipc::BuildQueryDiagnostics(host);
  result.ipc_ping_json = R"({"status":"ok","rtt_ms":1})";
  {
    std::ofstream output(logs_directory / "host-20260802.jsonl");
    output << R"({"event":"safe","api_key":"sk-runtime-secret","count":1,)"
              R"("candidate":"private candidate body","reading":"private reading body"})"
           << '\n';
    output << "invalid private input body\n";
  }
  {
    std::ofstream output(logs_directory / "host-20260802.jsonl.1");
    output << R"({"event":"rotated","surface":"private rotated surface"})" << '\n';
  }
  const auto old_log = logs_directory / "tip-20260701.jsonl";
  {
    std::ofstream output(old_log);
    output << R"({"event":"too_old_to_collect"})" << '\n';
  }
  std::filesystem::last_write_time(
      old_log, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8));

  const auto entries = diag::BuildCollectionEntries(result);
  const std::vector<std::string> expected_names = {
      "diag.json",       "settings.redacted.json",   "host-health.json",
      "ipc-ping.json",   "logs/host-20260802.jsonl", "logs/host-20260802.jsonl.1",
      "environment.txt", "crash-summary.txt",
  };
  ASSERT_EQ(entries.size(), expected_names.size());
  for (size_t index = 0; index < entries.size(); ++index) {
    EXPECT_EQ(entries[index].name, expected_names[index]);
  }
  std::string combined;
  for (const auto& entry : entries) combined += entry.content;
  EXPECT_EQ(combined.find("sk-secret"), std::string::npos);
  EXPECT_EQ(combined.find("sk-diagnostic"), std::string::npos);
  EXPECT_EQ(combined.find("private-token"), std::string::npos);
  EXPECT_EQ(combined.find("private prompt"), std::string::npos);
  EXPECT_EQ(combined.find("sk-runtime-secret"), std::string::npos);
  EXPECT_EQ(combined.find("private candidate body"), std::string::npos);
  EXPECT_EQ(combined.find("private reading body"), std::string::npos);
  EXPECT_EQ(combined.find("private rotated surface"), std::string::npos);
  EXPECT_EQ(combined.find("private input body"), std::string::npos);
  EXPECT_EQ(combined.find("too_old_to_collect"), std::string::npos);
  EXPECT_EQ(combined.find("alice"), std::string::npos);
  EXPECT_EQ(combined.find("bob"), std::string::npos);
  EXPECT_NE(combined.find("***redacted***"), std::string::npos);
  EXPECT_NE(combined.find("%USERPROFILE%"), std::string::npos);
  const auto host_json = j::Parse(result.host_health_json);
  ASSERT_TRUE(host_json.has_value());
  const auto* expected_selection = host_json->Find("backend_selection");
  ASSERT_NE(expected_selection, nullptr);
  for (const auto& entry : entries) {
    if (entry.name != "diag.json" && entry.name != "host-health.json") continue;
    const auto collected = j::Parse(entry.content);
    ASSERT_TRUE(collected.has_value()) << entry.name;
    const j::Value* selection = nullptr;
    if (entry.name == "diag.json") {
      const auto* checks = collected->GetArray("checks");
      ASSERT_NE(checks, nullptr);
      const auto model_check = std::find_if(checks->begin(), checks->end(), [](const auto& check) {
        return check.GetString("id") == "D-008";
      });
      ASSERT_NE(model_check, checks->end());
      const auto* details = model_check->Find("details");
      ASSERT_NE(details, nullptr);
      selection = details->Find("backend_selection");
    } else {
      selection = collected->Find("backend_selection");
      EXPECT_EQ(collected->GetString("backend"), "cpu");
    }
    ASSERT_NE(selection, nullptr) << entry.name;
    EXPECT_EQ(j::Stringify(*selection), j::Stringify(*expected_selection)) << entry.name;
  }

  std::filesystem::remove(settings_path, ec);
  std::filesystem::remove_all(logs_directory, ec);
}

TEST(DiagnosticsTest, CollectionNeverIncludesPublishedHandshakeToken) {
  const auto config_directory = TempPath("azookey-diag-handshake-token-config");
  const auto logs_directory = config_directory / "logs";
  std::error_code ec;
  std::filesystem::remove_all(config_directory, ec);
  ASSERT_TRUE(std::filesystem::create_directories(logs_directory));
  const auto token = azookey::ipc::GenerateHandshakeToken();
  ASSERT_TRUE(token);
  ASSERT_TRUE(azookey::ipc::PublishHandshakeToken(config_directory / "ipc-token", *token));
  const auto settings_path = config_directory / "settings.json";
  {
    std::ofstream output(settings_path);
    output << R"({"maxCandidates":9})";
  }
  {
    std::ofstream output(logs_directory / "host-20260802.jsonl");
    output << R"({"event":"query_latency","result":"ok"})" << '\n';
  }

  diag::ProbeResult result;
  result.settings_path = settings_path;
  result.logs_directory = logs_directory;
  result.report.timestamp_ms = 1;
  result.host_health_json = R"({"status":"ok"})";
  result.ipc_ping_json = R"({"status":"ok","rtt_ms":1})";
  const auto entries = diag::BuildCollectionEntries(result);
  ASSERT_FALSE(entries.empty());
  for (const auto& entry : entries) {
    EXPECT_EQ(entry.name.find("ipc-token"), std::string::npos) << entry.name;
    EXPECT_EQ(entry.content.find(*token), std::string::npos) << entry.name;
  }

  std::filesystem::remove_all(config_directory, ec);
}

TEST(DiagnosticsTest, RedactedSettingsKeepTypedControlsAndHideSensitiveValues) {
  const auto redacted = diag::RedactSettingsJson(R"json({
    "maxContextLength": 10,
    "includeContextInAITransform": true,
    "contextReselection": false,
    "maxCandidates": 9,
    "emojiMaxCandidates": 12,
    "emojiTriggerMinQueryLength": 1,
    "openAiApiKey": "sk-secret",
    "promptPrefixByApp": {"app.exe": "private prompt"},
    "profilesByApp": {"app.exe": {
      "promptPrefix": "private profile prompt",
      "candidateTagBoosts": {"technical": 1.5},
      "privacyMode": "private"
    }},
    "privacy": {"custom": {"aiCandidate": true}},
    "unknownSecret": {"nested": "private value"},
    "unknownToken": ["private array value"],
    "unexpected": {"maxCandidates": "private malformed value"}
  })json");
  const auto value = j::Parse(redacted);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value->GetNumber("maxContextLength"), 10);
  EXPECT_EQ(value->GetBool("includeContextInAITransform"), true);
  EXPECT_EQ(value->GetBool("contextReselection"), false);
  EXPECT_EQ(value->GetNumber("maxCandidates"), 9);
  EXPECT_EQ(value->GetNumber("emojiMaxCandidates"), 12);
  EXPECT_EQ(value->GetNumber("emojiTriggerMinQueryLength"), 1);
  EXPECT_EQ(value->GetString("openAiApiKey"), "***redacted***");
  const auto* prompts = value->Find("promptPrefixByApp");
  ASSERT_NE(prompts, nullptr);
  EXPECT_EQ(prompts->GetString("app.exe"), "***redacted***");
  const auto* profiles = value->Find("profilesByApp");
  ASSERT_NE(profiles, nullptr);
  const auto* profile = profiles->Find("app.exe");
  ASSERT_NE(profile, nullptr);
  EXPECT_EQ(profile->GetString("promptPrefix"), "***redacted***");
  const auto* boosts = profile->Find("candidateTagBoosts");
  ASSERT_NE(boosts, nullptr);
  EXPECT_EQ(boosts->GetNumber("technical"), 1.5);
  EXPECT_EQ(profile->GetString("privacyMode"), "private");
  const auto* privacy = value->Find("privacy");
  ASSERT_NE(privacy, nullptr);
  const auto* custom = privacy->Find("custom");
  ASSERT_NE(custom, nullptr);
  EXPECT_EQ(custom->GetBool("aiCandidate"), true);
  // Keys the schema does not name are replaced by numbered placeholders, in key order.
  const auto* unexpected = value->Find("***redacted-key-1***");
  ASSERT_NE(unexpected, nullptr);
  EXPECT_EQ(unexpected->GetString("***redacted-key-1***"), "***redacted***");
  EXPECT_EQ(value->GetString("***redacted-key-2***"), "***redacted***");
  EXPECT_EQ(value->GetString("***redacted-key-3***"), "***redacted***");
  for (const auto& name : {"unknownSecret", "unknownToken", "unexpected"}) {
    EXPECT_EQ(redacted.find(name), std::string::npos) << name;
  }
  EXPECT_EQ(redacted.find("private prompt"), std::string::npos);
  EXPECT_EQ(redacted.find("private malformed value"), std::string::npos);
}

TEST(DiagnosticsTest, RedactedSettingsKeepSchemaTypedValuesUnderBodyFieldNames) {
  const auto redacted = diag::RedactSettingsJson(R"json({
    "typoCorrection": {
      "maxReadingHypotheses": 99,
      "minConfidenceForTopCandidate": 0.75,
      "disableInSecretApps": false,
      "futureNote": "private future note"
    },
    "inlineEnglishCandidates": false,
    "fullWidthEnglishCandidate": true,
    "maxCandidates": "private malformed value",
    "contextReselection": {"note": "private nested value"},
    "openAiApiKey": "dpapi:AQID",
    "unknownNote": "private unknown note",
    "unknownCount": 3,
    "unknownNull": null,
    "profilesByApp": ["private array value", 7777]
  })json");
  const auto value = j::Parse(redacted);
  ASSERT_TRUE(value.has_value());
  const auto* typo = value->Find("typoCorrection");
  ASSERT_NE(typo, nullptr);
  // Outside the schema's range or enum, these are still only a number or a boolean.
  EXPECT_EQ(typo->GetNumber("maxReadingHypotheses"), 99);
  EXPECT_EQ(typo->GetNumber("minConfidenceForTopCandidate"), 0.75);
  EXPECT_EQ(typo->GetBool("disableInSecretApps"), false);
  EXPECT_EQ(typo->GetString("***redacted-key-1***"), "***redacted***");
  EXPECT_EQ(value->GetBool("inlineEnglishCandidates"), false);
  EXPECT_EQ(value->GetBool("fullWidthEnglishCandidate"), true);
  EXPECT_EQ(value->GetString("maxCandidates"), "***redacted***");
  EXPECT_EQ(value->GetString("contextReselection"), "***redacted***");
  EXPECT_EQ(value->GetString("openAiApiKey"), "***redacted***");
  // An unknown top-level key keeps a number or boolean value but loses its name, in key order
  // (unknownCount, unknownNote, unknownNull).
  EXPECT_EQ(value->GetNumber("***redacted-key-1***"), 3);
  EXPECT_EQ(value->GetString("***redacted-key-2***"), "***redacted***");
  EXPECT_EQ(value->GetString("***redacted-key-3***"), "***redacted***");
  for (const auto& name : {"futureNote", "unknownNote", "unknownCount", "unknownNull"}) {
    EXPECT_EQ(redacted.find(name), std::string::npos) << name;
  }
  // A known path holding a container of another type is redacted whole, numbers included.
  EXPECT_EQ(value->GetString("profilesByApp"), "***redacted***");
  EXPECT_EQ(redacted.find("7777"), std::string::npos);
  EXPECT_EQ(redacted.find("private"), std::string::npos);
  EXPECT_EQ(redacted.find("AQID"), std::string::npos);
}

TEST(DiagnosticsTest, RedactedSettingsHideUnknownKeyNamesInMapsAndArrays) {
  const auto redacted = diag::RedactSettingsJson(R"json({
    "profilesByApp": {"app.exe": {"privacyMode": "private", "futureSetting": 5}},
    "model": {"benchmarkHistory": [{"futureField": true, "extraNote": 7}]},
    "***redacted-key-1***": 1,
    "unknownCount": 2
  })json");
  const auto value = j::Parse(redacted);
  ASSERT_TRUE(value.has_value());
  // A map key and a known key stay readable; an unknown key inside a map value does not.
  const auto* profile = value->Find("profilesByApp")->Find("app.exe");
  ASSERT_NE(profile, nullptr);
  EXPECT_EQ(profile->GetString("privacyMode"), "private");
  EXPECT_EQ(profile->GetNumber("***redacted-key-1***"), 5);
  // The unknown key inside an array element is hidden too.
  const auto* history = value->Find("model")->GetArray("benchmarkHistory");
  ASSERT_NE(history, nullptr);
  ASSERT_EQ(history->size(), 1u);
  // Numbered in key order: extraNote, then futureField.
  EXPECT_EQ((*history)[0].GetNumber("***redacted-key-1***"), 7);
  EXPECT_EQ((*history)[0].GetBool("***redacted-key-2***"), true);
  // A placeholder name that already exists in the input is skipped, never overwritten: both
  // unknown top-level keys survive under the next free numbers.
  EXPECT_EQ(value->GetNumber("***redacted-key-2***"), 1);
  EXPECT_EQ(value->GetNumber("***redacted-key-3***"), 2);
  for (const auto& name : {"futureSetting", "futureField", "extraNote", "unknownCount"}) {
    EXPECT_EQ(redacted.find(name), std::string::npos) << name;
  }
}

TEST(DiagnosticsTest, RedactedSettingsKeepMapKeysThatContainATokenPrefix) {
  // "sk-" in the middle of an app name is not a credential. Rewriting the key would hide the app
  // name, and two rewritten keys could become the same key.
  const auto redacted = diag::RedactSettingsJson(R"json({
    "profilesByApp": {
      "task-x.exe": {"privacyMode": "private"},
      "mask-y.exe": {"privacyMode": "private"},
      "ta***redacted***": {"privacyMode": "private"}
    }
  })json");
  const auto value = j::Parse(redacted);
  ASSERT_TRUE(value.has_value());
  const auto* profiles = value->FindObject("profilesByApp");
  ASSERT_NE(profiles, nullptr);
  EXPECT_EQ(profiles->size(), 3u);
  for (const auto& name : {"task-x.exe", "mask-y.exe", "ta***redacted***"}) {
    const auto found = profiles->find(name);
    ASSERT_NE(found, profiles->end()) << name;
    EXPECT_EQ(found->second.GetString("privacyMode"), "private") << name;
  }
}

TEST(DiagnosticsTest, RedactedSettingsStillRedactFreeTextInKeptStringValues) {
  const std::string secret(24, 'a');
  const auto redacted = diag::RedactSettingsJson(R"json({
    "openAiModel": "sk-)json" + secret + R"json(",
    "model": {"selectedPath": "C:\\Users\\alice\\models\\m.gguf"},
    "reranker": {"tinyNeuralModelPath": "C:\\Users\\alice\\models\\tiny.onnx"},
    "bracketPairingApps": ["sk-)json" + secret + R"json("],
    "openAiApiEndpoint": "https://example.invalid/Bearer )json" +
                                                 secret + R"json("
  })json");
  const auto value = j::Parse(redacted);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value->GetString("openAiModel"), "***redacted***");
  EXPECT_EQ(value->Find("model")->GetString("selectedPath"), "%USERPROFILE%\\models\\m.gguf");
  ASSERT_TRUE(value->Find("reranker"));
  EXPECT_EQ(value->Find("reranker")->GetString("tinyNeuralModelPath"),
            "%USERPROFILE%\\models\\tiny.onnx");
  EXPECT_EQ(redacted.find(secret), std::string::npos);
  EXPECT_EQ(redacted.find("alice"), std::string::npos);
}

TEST(DiagnosticsTest, RedactedSettingsHideEndpointCredentialsAndKeepTheHost) {
  const std::string userinfo(24, 'a');
  const std::string query(24, 'b');
  const std::string fragment(24, 'c');
  const auto endpoint = [](const std::string& settings) {
    const auto value = j::Parse(diag::RedactSettingsJson(settings));
    return value ? value->GetString("openAiApiEndpoint") : std::nullopt;
  };

  const auto with_credentials = R"({"openAiApiEndpoint":"https://user:)" + userinfo +
                                R"(@example.invalid:8443/v1?api-key=)" + query + "#" + fragment +
                                R"("})";
  const auto redacted = diag::RedactSettingsJson(with_credentials);
  EXPECT_EQ(endpoint(with_credentials),
            "https://***redacted***@example.invalid:8443/v1?***redacted***");
  for (const auto& secret : {userinfo, query, fragment, std::string("user:")}) {
    EXPECT_EQ(redacted.find(secret), std::string::npos) << secret;
  }
  EXPECT_EQ(endpoint(R"({"openAiApiEndpoint":"https://example.invalid/v1#)" + fragment + R"("})"),
            "https://example.invalid/v1#***redacted***");
  EXPECT_EQ(endpoint(R"({"openAiApiEndpoint":"http://127.0.0.1:18089/v1"})"),
            "http://127.0.0.1:18089/v1");

  // Malformed endpoints redact more rather than leak part of a credential.
  const std::string malformed(24, 'd');
  const auto malformed_endpoint = [&](const std::string& url) {
    return endpoint(R"({"openAiApiEndpoint":")" + url + R"("})");
  };
  EXPECT_EQ(malformed_endpoint("https://user:" + malformed + "/x@example.invalid/v1"),
            "https://***redacted***@example.invalid/v1");
  EXPECT_EQ(malformed_endpoint("user:" + malformed + "@example.invalid/x://y"),
            "***redacted***@example.invalid/x://y");
  EXPECT_EQ(malformed_endpoint("https:/user:" + malformed + "@example.invalid/v1"),
            "***redacted***@example.invalid/v1");
  EXPECT_EQ(malformed_endpoint("user:" + malformed + "://x@example.invalid/v1"),
            "***redacted***@example.invalid/v1");
  EXPECT_EQ(malformed_endpoint("https://user:" + malformed + "?x@example.invalid/v1"),
            "https://***redacted***");
  EXPECT_EQ(malformed_endpoint("https://example.invalid/v1?k=x@" + malformed),
            "https://***redacted***");
  // Percent-encoded separators hide where a credential ends.
  EXPECT_EQ(malformed_endpoint("https://user:" + malformed + "%40api.example.invalid/v1"),
            "https://***redacted***");
  EXPECT_EQ(malformed_endpoint("https://example.invalid/v1%3Fapi-key=" + malformed),
            "https://***redacted***");

  // Well-formed boundaries.
  EXPECT_EQ(malformed_endpoint("http://u:p@[::1]:8080/v1"), "http://***redacted***@[::1]:8080/v1");
  EXPECT_EQ(malformed_endpoint("HTTPS://u:p@h"), "HTTPS://***redacted***@h");
  EXPECT_EQ(malformed_endpoint("https://a@b@h"), "https://***redacted***@h");
  EXPECT_EQ(malformed_endpoint("u:p@h?k=x"), "***redacted***@h?***redacted***");
}

// One sample per schema path: a numbered marker for each free-text string, the first enum value,
// true for booleans and the minimum (or 1) for numbers. Map entries are keyed "app.exe".
struct SettingsSchemaSample {
  std::vector<std::pair<std::string, std::string>> free_text;
  std::vector<std::pair<std::string, j::Value>> typed;
};

j::Value SampleSettingsValue(const j::Value& schema, const std::string& path,
                             SettingsSchemaSample& sample) {
  std::string type;
  if (const auto name = schema.GetString("type")) {
    type = *name;
  } else if (const auto* names = schema.GetArray("type");
             names && !names->empty() && names->front().IsString()) {
    type = names->front().AsString();
  }
  if (const auto* values = schema.GetArray("enum"); values && !values->empty()) {
    sample.typed.emplace_back(path, values->front());
    return values->front();
  }
  if (type == "object") {
    j::Object object;
    if (const auto* properties = schema.FindObject("properties")) {
      for (const auto& [key, child] : *properties) {
        object.emplace(key, SampleSettingsValue(child, path + "/" + key, sample));
      }
    }
    if (const auto* additional = schema.Find("additionalProperties");
        additional && additional->IsObject()) {
      object.emplace("app.exe", SampleSettingsValue(*additional, path + "/*", sample));
    }
    return j::Value(std::move(object));
  }
  if (type == "array") {
    j::Array array;
    if (const auto* items = schema.Find("items")) {
      array.emplace_back(SampleSettingsValue(*items, path + "/[]", sample));
    }
    return j::Value(std::move(array));
  }
  if (type == "string") {
    auto marker = "free-text-" + std::to_string(sample.free_text.size());
    sample.free_text.emplace_back(path, marker);
    return j::Value(marker);
  }
  j::Value value =
      type == "boolean" ? j::Value(true) : j::Value(schema.GetNumber("minimum").value_or(1));
  sample.typed.emplace_back(path, value);
  return value;
}

const j::Value* FindSettingsPath(const j::Value& root, const std::string& path) {
  const j::Value* current = &root;
  size_t start = 1;
  while (current && start < path.size()) {
    const auto end = std::min(path.find('/', start), path.size());
    const auto segment = path.substr(start, end - start);
    if (segment == "[]") {
      current =
          current->IsArray() && !current->AsArray().empty() ? &current->AsArray().front() : nullptr;
    } else {
      current = current->Find(segment == "*" ? "app.exe" : segment);
    }
    start = end + 1;
  }
  return current;
}

bool SameSettingsScalar(const j::Value& actual, const j::Value& expected) {
  if (expected.IsBool()) return actual.IsBool() && actual.AsBool() == expected.AsBool();
  if (expected.IsNumber()) return actual.IsNumber() && actual.AsNumber() == expected.AsNumber();
  return actual.IsString() && expected.IsString() && actual.AsString() == expected.AsString();
}

TEST(DiagnosticsTest, RedactedSettingsClassifyEveryFreeTextSchemaPath) {
  // Free-text settings whose names the body-field test does not match stay readable. A free-text
  // key added to the schema fails here until it is redacted or reviewed into this list.
  const std::vector<std::string> reviewed = {
      "/profilesByApp/*/profileName",
      "/bracketPairingApps/[]",
      "/bracketPairsPath",
      "/punctuationRulesPath",
      "/customRomajiTablePath",
      "/privacy/secureApps/[]",
      "/openAiApiEndpoint",
      "/openAiModel",
      "/model/selectedPath",
      "/model/benchmarkHistory/[]/path",
      "/model/benchmarkHistory/[]/completedAt",
      "/model/benchmarkHistory/[]/error",
      "/inlineEnglishDictionaryPath",
      "/reranker/tinyNeuralModelPath",
      "/symbolDataPath",
      "/emojiDataPath",
      "/safeMode/enteredAt",
  };
  std::ifstream input(
      std::filesystem::path(AZOOKEY_TEST_SOURCE_DIR) / "settings/mvp-settings.schema.json",
      std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  const auto schema = j::Parse(text);
  ASSERT_TRUE(schema.has_value());
  SettingsSchemaSample sample;
  const auto settings = SampleSettingsValue(*schema, "", sample);
  const auto redacted = j::Parse(diag::RedactSettingsJson(j::Stringify(settings)));
  ASSERT_TRUE(redacted.has_value());

  for (const auto& [path, marker] : sample.free_text) {
    const auto* value = FindSettingsPath(*redacted, path);
    ASSERT_NE(value, nullptr) << path;
    const bool listed = std::find(reviewed.begin(), reviewed.end(), path) != reviewed.end();
    EXPECT_TRUE(SameSettingsScalar(*value, j::Value(listed ? marker : "***redacted***"))) << path;
  }
  for (const auto& path : reviewed) {
    EXPECT_TRUE(std::any_of(sample.free_text.begin(), sample.free_text.end(),
                            [&](const auto& item) { return item.first == path; }))
        << path;
  }
  EXPECT_FALSE(sample.typed.empty());
  for (const auto& [path, expected] : sample.typed) {
    const auto* value = FindSettingsPath(*redacted, path);
    ASSERT_NE(value, nullptr) << path;
    EXPECT_TRUE(SameSettingsScalar(*value, expected)) << path;
  }
}

TEST(DiagnosticsTest, CollectionBoundsEachRuntimeLogAndReportsTruncation) {
  const auto logs_directory = TempPath("azookey-diag-bounded-runtime-logs");
  std::error_code ec;
  std::filesystem::remove_all(logs_directory, ec);
  ASSERT_TRUE(std::filesystem::create_directories(logs_directory));
  {
    std::ofstream output(logs_directory / "tip-20260802.jsonl.1");
    for (int index = 0; index < 30000; ++index) {
      output << R"({"event":"bulk","candidate":"private body","index":)" << index << "}\n";
    }
  }

  diag::ProbeResult result;
  result.logs_directory = logs_directory;
  const auto entries = diag::BuildCollectionEntries(result);
  const auto log = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
    return entry.name == "logs/tip-20260802.jsonl.1";
  });
  const auto note = std::find_if(entries.begin(), entries.end(),
                                 [](const auto& entry) { return entry.name == "logs/README.txt"; });
  ASSERT_NE(log, entries.end());
  ASSERT_NE(note, entries.end());
  EXPECT_LE(log->content.size(), 1024U * 1024U);
  EXPECT_EQ(log->content.find("private body"), std::string::npos);
  EXPECT_NE(log->content.find(R"("index":29999)"), std::string::npos);
  EXPECT_NE(note->content.find("Truncated files: 1"), std::string::npos);

  std::filesystem::remove_all(logs_directory, ec);
}

TEST(DiagnosticsTest, CollectionBoundsTotalRuntimeLogBytes) {
  const auto logs_directory = TempPath("azookey-diag-total-bounded-runtime-logs");
  std::error_code ec;
  std::filesystem::remove_all(logs_directory, ec);
  ASSERT_TRUE(std::filesystem::create_directories(logs_directory));
  const std::string padding(220, 'x');
  for (int file_index = 1; file_index <= 9; ++file_index) {
    const auto path = logs_directory / ("tip-2026080" + std::to_string(file_index) + ".jsonl.1");
    std::ofstream output(path);
    for (int line_index = 0; line_index < 6000; ++line_index) {
      output << R"({"event":"bulk","detail":")" << padding << R"(","index":)" << line_index
             << "}\n";
    }
  }

  diag::ProbeResult result;
  result.logs_directory = logs_directory;
  const auto entries = diag::BuildCollectionEntries(result);
  uintmax_t collected_log_bytes = 0;
  const diag::ArchiveEntry* note = nullptr;
  for (const auto& entry : entries) {
    if (entry.name.rfind("logs/tip-", 0) == 0) collected_log_bytes += entry.content.size();
    if (entry.name == "logs/README.txt") note = &entry;
  }
  EXPECT_LE(collected_log_bytes, 8U * 1024U * 1024U);
  ASSERT_NE(note, nullptr);
  EXPECT_NE(note->content.find("8388608 bytes total"), std::string::npos);

  std::filesystem::remove_all(logs_directory, ec);
}

TEST(DiagnosticsTest, LoadedModelMustMatchSelectedModelPath) {
  diag::Snapshot snapshot;
  snapshot.model_enabled = true;
  snapshot.selected_model_path = R"(C:\Models\selected.gguf)";
  snapshot.selected_model_exists = true;
  snapshot.selected_model_valid = true;
  azookey::ipc::QueryDiagnosticsPayload host;
  host.model_loaded = true;
  host.loaded_model_path = R"(C:\Models\other.gguf)";
  host.engine = "llama_cpp";
  host.backend = "cpu";
  host.fallback_state = "healthy";
  snapshot.host_diagnostics = host;

  const auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto model_check = std::find_if(report.checks.begin(), report.checks.end(),
                                        [](const auto& check) { return check.id == "D-008"; });
  ASSERT_NE(model_check, report.checks.end());
  EXPECT_EQ(model_check->status, diag::Status::Warning);
  const auto details = j::Parse(model_check->details_json);
  ASSERT_TRUE(details.has_value());
  EXPECT_FALSE(details->GetBool("loaded").value_or(true));
}

#ifdef _WIN32
TEST(DiagnosticsTest, LoadedUnicodeModelPathsPreserveComparisonAndRedaction) {
  const auto utf8 = [](const char8_t* path) {
    return azookey::core::PathToUtf8(std::filesystem::path(path));
  };
  diag::Snapshot snapshot;
  snapshot.model_enabled = true;
  snapshot.selected_model_path = utf8(u8"C:\\Users\\private-user\\\uD55C\U00020BB7\\Model.GGUF");
  snapshot.selected_model_exists = true;
  snapshot.selected_model_valid = true;
  azookey::ipc::QueryDiagnosticsPayload host;
  host.model_loaded = true;
  host.engine = "llama_cpp";
  host.backend = "cpu";
  host.fallback_state = "healthy";
  host.backend_selection = BackendSelectionFixture();

  for (const auto* loaded_path :
       {u8"C:\\Users\\private-user\\\uD55C\U00020BB7\\Model.GGUF",
        u8"c:/users/private-user/\uD55C\U00020BB7/./model.gguf",
        u8"C:\\Users\\private-user\\\uD55C\U00020BB7\\child\\..\\MODEL.GGUF",
        u8"C:\\Users\\private-user\\\uD55C\U00020BB7\\other.gguf"}) {
    SCOPED_TRACE(utf8(loaded_path));
    host.loaded_model_path = utf8(loaded_path);
    snapshot.host_diagnostics = host;
    diag::Report report;
    ASSERT_NO_THROW(report = diag::EvaluateSnapshot(snapshot, 1));
    const bool expected_loaded = host.loaded_model_path->find("other.gguf") == std::string::npos;
    bool seen_d007 = false;
    bool seen_d008 = false;
    for (const auto& check : report.checks) {
      if (check.id == "D-007") {
        seen_d007 = true;
        EXPECT_EQ(check.status, diag::Status::Ok);
      }
      if (check.id == "D-008") {
        seen_d008 = true;
        EXPECT_EQ(check.status, expected_loaded ? diag::Status::Ok : diag::Status::Warning);
        const auto details = j::Parse(check.details_json);
        ASSERT_TRUE(details.has_value());
        EXPECT_EQ(details->GetBool("loaded"), std::optional<bool>(expected_loaded));
        const auto* selection = details->Find("backend_selection");
        ASSERT_NE(selection, nullptr);
        EXPECT_EQ(selection->GetString("reason"), "vulkan_candidate");
      }
    }
    EXPECT_TRUE(seen_d007);
    EXPECT_TRUE(seen_d008);
    std::string json;
    ASSERT_NO_THROW(json = diag::SerializeReport(report));
    EXPECT_TRUE(j::Parse(json).has_value());
    EXPECT_EQ(json.find("private-user"), std::string::npos);
    EXPECT_NE(json.find("%USERPROFILE%"), std::string::npos);
  }
}
#endif

TEST(DiagnosticsTest, UnicodeLogNamesCanBeProbedAndCollectedWithoutLeakingBodies) {
  const auto directory = UniqueTempDirectory("azookey-diag-unicode-logs-");
  const auto log_name = std::filesystem::path(u8"host-\uD55C\U00020BB7.jsonl");
  const auto unrelated_name = std::filesystem::path(u8"\uD55C\U00020BB7.txt");
  {
    std::ofstream output(directory / log_name);
    output << R"({"event":"unicode_path","input_text":"private body"})" << '\n';
  }
  {
    std::ofstream output(directory / unrelated_name);
  }
  EXPECT_NO_THROW(EXPECT_TRUE(diag::ProbeLogsDirectory(directory)));
  diag::ProbeResult result;
  result.logs_directory = directory;
  std::vector<diag::ArchiveEntry> entries;
  ASSERT_NO_THROW(entries = diag::BuildCollectionEntries(result));
  const auto expected_name = "logs/" + azookey::core::PathToUtf8(log_name);
  const auto log = std::find_if(entries.begin(), entries.end(),
                                [&](const auto& entry) { return entry.name == expected_name; });
  ASSERT_NE(log, entries.end());
  EXPECT_NE(log->content.find("unicode_path"), std::string::npos);
  EXPECT_EQ(log->content.find("private body"), std::string::npos);
  std::error_code ec;
  std::filesystem::remove_all(directory, ec);
}

TEST(DiagnosticsTest, UnicodeCollectionOutputPreservesPathAndStatus) {
  const auto directory = UniqueTempDirectory("azookey-diag-unicode-output-");
  const auto output = directory / std::filesystem::path(u8"\uD55C\U00020BB7.zip");
  std::string error;
  ASSERT_TRUE(diag::WriteZip(output, {{"diag.json", "{}"}}, &error)) << error;
  EXPECT_GT(std::filesystem::file_size(output), 0U);
  for (const auto status : {diag::Status::Ok, diag::Status::Warning, diag::Status::Error}) {
    std::string response;
    ASSERT_NO_THROW(response = diag::detail::SerializeCollectionResult(output, status));
    const auto json = j::Parse(response);
    ASSERT_TRUE(json.has_value());
    EXPECT_EQ(json->GetString("output"), azookey::core::PathToUtf8(output));
    EXPECT_EQ(json->GetString("status"), diag::StatusName(status));
    EXPECT_EQ(json->AsObject().size(), 2U);
  }
  std::error_code ec;
  std::filesystem::remove_all(directory, ec);
}

#ifdef _WIN32
TEST(DiagnosticsTest, MalformedUtf8ModelPathKeepsReplacementWithoutAcpFallback) {
  diag::Snapshot snapshot;
  snapshot.model_enabled = true;
  snapshot.selected_model_path = std::string("C:\\Models\\") + '\xFF' + ".gguf";
  snapshot.selected_model_exists = true;
  snapshot.selected_model_valid = true;
  azookey::ipc::QueryDiagnosticsPayload host;
  host.model_loaded = true;
  host.loaded_model_path =
      azookey::core::PathToUtf8(std::filesystem::path(u8"C:\\Models\\\uFFFD.gguf"));
  host.engine = "llama_cpp";
  snapshot.host_diagnostics = host;
  diag::Report report;
  ASSERT_NO_THROW(report = diag::EvaluateSnapshot(snapshot, 1));
  const auto model_check = std::find_if(report.checks.begin(), report.checks.end(),
                                        [](const auto& check) { return check.id == "D-008"; });
  ASSERT_NE(model_check, report.checks.end());
  const auto details = j::Parse(model_check->details_json);
  ASSERT_TRUE(details.has_value());
  EXPECT_EQ(details->GetBool("loaded"), std::optional<bool>(true));
}
#endif

TEST(DiagnosticsTest, StoredZipContainsOnlyDeclaredMembers) {
  const auto zip_path = TempPath("azookey-diag-test.zip");
  std::string error;
  ASSERT_TRUE(
      diag::WriteZip(zip_path, {{"diag.json", "{}"}, {"environment.txt", "safe\n"}}, &error))
      << error;
  std::ifstream input(zip_path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  ASSERT_GE(bytes.size(), 4U);
  EXPECT_EQ(bytes.substr(0, 4), std::string("PK\x03\x04", 4));
  ASSERT_GE(bytes.size(), 14U);
  const auto dos_date = static_cast<uint16_t>(static_cast<unsigned char>(bytes[12])) |
                        (static_cast<uint16_t>(static_cast<unsigned char>(bytes[13])) << 8);
  EXPECT_NE(dos_date, 0);
  EXPECT_NE(bytes.find("diag.json"), std::string::npos);
  EXPECT_NE(bytes.find("environment.txt"), std::string::npos);
  EXPECT_NE(bytes.find("safe\n"), std::string::npos);

  std::error_code ec;
  std::filesystem::remove(zip_path, ec);
}

TEST(DiagnosticsTest, FailedZipWriteRemovesTruncatedOutput) {
  const auto zip_path = TempPath("azookey-diag-invalid.zip");
  {
    std::ofstream output(zip_path, std::ios::binary);
    output << "previous";
  }
  std::string error;
  EXPECT_FALSE(diag::WriteZip(zip_path, {{"../invalid", "data"}}, &error));
  EXPECT_FALSE(std::filesystem::exists(zip_path));
}

TEST(DiagnosticsTest, ProbesFilesWrittenByRuntimeStores) {
  const auto learning_path = TempPath("azookey-diag-learning.tsv");
  const auto dictionary_path = TempPath("azookey-diag-user-dictionary.json");
  std::error_code ec;
  std::filesystem::remove(learning_path, ec);
  std::filesystem::remove(dictionary_path, ec);

  azookey::learning::LearningStore learning(learning_path.string());
  learning.Observe("よみ", "表記", 0.8, 100);
  ASSERT_TRUE(learning.Save());
  uint64_t learning_entries = 0;
  bool migration_available = true;
  EXPECT_TRUE(diag::ProbeLearningStoreFile(learning_path, &learning_entries, &migration_available));
  EXPECT_EQ(learning_entries, 1);
  EXPECT_FALSE(migration_available);

  azookey::learning::UserDictionary dictionary(dictionary_path.string());
  EXPECT_TRUE(dictionary.Add({"単語", "たんご", std::nullopt, std::nullopt, std::nullopt}));
  ASSERT_TRUE(dictionary.Save());
  uint64_t dictionary_entries = 0;
  uint64_t skipped_entries = 0;
  EXPECT_TRUE(
      diag::ProbeUserDictionaryFile(dictionary_path, &dictionary_entries, &skipped_entries));
  EXPECT_EQ(dictionary_entries, 1);
  EXPECT_EQ(skipped_entries, 0);

  std::filesystem::remove(learning_path, ec);
  std::filesystem::remove(dictionary_path, ec);
}

TEST(DiagnosticsTest, LegacyLearningStoreIsWarningOnlyWhenReadable) {
  const auto directory = UniqueTempDirectory("azookey-diag-legacy-learning-");
  const auto path = directory / "learning.tsv";
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "yomi\tsurface\t0.8 100\n";
  }
  uint64_t entries = 0;
  bool migration_available = false;
  EXPECT_TRUE(diag::ProbeLearningStoreFile(path, &entries, &migration_available));
  EXPECT_EQ(entries, 1U);
  EXPECT_TRUE(migration_available);

  diag::Snapshot snapshot;
  snapshot.learning_store_migration_available = migration_available;
  auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto check = std::find_if(report.checks.begin(), report.checks.end(),
                                  [](const auto& item) { return item.id == "D-010"; });
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Warning);

  snapshot.learning_store_valid = false;
  report = diag::EvaluateSnapshot(snapshot, 1);
  const auto failed_check = std::find_if(report.checks.begin(), report.checks.end(),
                                         [](const auto& item) { return item.id == "D-010"; });
  ASSERT_NE(failed_check, report.checks.end());
  EXPECT_EQ(failed_check->status, diag::Status::Error);
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "invalid learning record\n";
  }
  EXPECT_FALSE(diag::ProbeLearningStoreFile(path, &entries, &migration_available));
  EXPECT_FALSE(migration_available);
  std::error_code ec;
  std::filesystem::remove_all(directory, ec);
}

TEST(DiagnosticsTest, RetainedEncryptedLegacyLearningWarnsUntilRemovedWithoutExposingText) {
  if (!azookey::learning::DpapiCrypto().IsAvailable()) {
    GTEST_SKIP() << "DPAPI is unavailable on this platform";
  }
  const auto directory = UniqueTempDirectory("azookey-diag-retained-learning-");
  const auto path = directory / "learning.tsv";
  azookey::learning::LearningStore learning(path.string());
  learning.Observe("private-reading", "private-surface", 0.8, 100);
  ASSERT_TRUE(learning.Save());
  ASSERT_TRUE(azookey::learning::WriteProtectedText(
      path, "private-reading\tprivate-surface\t0.8 100\n", azookey::learning::DpapiCrypto()));

  uint64_t entries = 0;
  bool migration_available = true;
  bool legacy_retained = false;
  ASSERT_TRUE(diag::ProbeLearningStoreFile(path, &entries, &migration_available, &legacy_retained));
  EXPECT_EQ(entries, 1U);
  EXPECT_FALSE(migration_available);
  EXPECT_TRUE(legacy_retained);
  diag::Snapshot snapshot;
  snapshot.learning_entries = entries;
  snapshot.learning_store_legacy_retained = legacy_retained;
  auto report = diag::EvaluateSnapshot(snapshot, 1);
  auto check = std::find_if(report.checks.begin(), report.checks.end(),
                            [](const auto& item) { return item.id == "D-010"; });
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Warning);
  EXPECT_EQ(check->message, "Legacy learning store cleanup is pending");
  const auto details = j::Parse(check->details_json);
  ASSERT_TRUE(details);
  EXPECT_EQ(details->GetBool("legacy_retained"), true);
  const auto json = diag::SerializeReport(report);
  EXPECT_EQ(json.find("private-reading"), std::string::npos);
  EXPECT_EQ(json.find("private-surface"), std::string::npos);

  // Other legacy artifacts are preserved and do not represent pending encrypted cleanup.
  for (const auto* suffix : {"", ".bak", ".corrupt-100"}) {
    std::ofstream output(path.string() + suffix, std::ios::binary);
    output << "private-reading\tprivate-surface\t0.8 100\n";
  }
  ASSERT_TRUE(std::filesystem::remove(azookey::learning::EncryptedPathFor(path)));
  ASSERT_TRUE(diag::ProbeLearningStoreFile(path, &entries, &migration_available, &legacy_retained));
  EXPECT_FALSE(legacy_retained);
  EXPECT_FALSE(migration_available);
  snapshot.learning_store_legacy_retained = legacy_retained;
  report = diag::EvaluateSnapshot(snapshot, 1);
  check = std::find_if(report.checks.begin(), report.checks.end(),
                       [](const auto& item) { return item.id == "D-010"; });
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Ok);
  const auto cleaned_details = j::Parse(check->details_json);
  ASSERT_TRUE(cleaned_details);
  EXPECT_EQ(cleaned_details->GetBool("legacy_retained"), false);
  std::error_code ec;
  std::filesystem::remove_all(directory, ec);
}

TEST(DiagnosticsTest, UnreadableV2LearningTakesPriorityOverRetainedLegacyWarning) {
  const auto directory = UniqueTempDirectory("azookey-diag-corrupt-v2-learning-");
  const auto path = directory / "learning.tsv";
  for (const auto& plain_path : {path, azookey::learning::LearningStoreV2PathFor(path)}) {
    std::ofstream output(azookey::learning::EncryptedPathFor(plain_path), std::ios::binary);
    output << "invalid encrypted learning";
  }
  uint64_t entries = 99;
  bool migration_available = true;
  bool legacy_retained = false;
  const bool valid =
      diag::ProbeLearningStoreFile(path, &entries, &migration_available, &legacy_retained);
  EXPECT_FALSE(valid);
  EXPECT_EQ(entries, 0U);
  EXPECT_FALSE(migration_available);
  EXPECT_TRUE(legacy_retained);
  diag::Snapshot snapshot;
  snapshot.learning_store_valid = valid;
  snapshot.learning_store_legacy_retained = legacy_retained;
  const auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto check = std::find_if(report.checks.begin(), report.checks.end(),
                                  [](const auto& item) { return item.id == "D-010"; });
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Error);
  EXPECT_EQ(check->message, "Learning store is unreadable or corrupt");
  EXPECT_TRUE(std::filesystem::exists(azookey::learning::EncryptedPathFor(path)));
  std::error_code ec;
  std::filesystem::remove_all(directory, ec);
}

// D-010 (typo-correction-learning-spec section 12.8): a typo v2 store the
// Host rebuilt from a corrupt file at its start warns for that run, after the
// learning store's own findings.
TEST(DiagnosticsTest, RebuiltTypoStoreWarnsAfterTheLearningStoreFindings) {
  diag::Snapshot snapshot;
  azookey::ipc::QueryDiagnosticsPayload host;
  host.engine = "mock";
  host.backend = "cpu";
  host.fallback_state = "healthy";
  snapshot.host_diagnostics = host;
  const auto is_d010 = [](const auto& item) { return item.id == "D-010"; };

  auto report = diag::EvaluateSnapshot(snapshot, 1);
  auto check = std::find_if(report.checks.begin(), report.checks.end(), is_d010);
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Ok);
  auto details = j::Parse(check->details_json);
  ASSERT_TRUE(details);
  EXPECT_FALSE(details->GetBool("typo_store_rebuilt").has_value());

  snapshot.host_diagnostics->typo_store_rebuilt = true;
  report = diag::EvaluateSnapshot(snapshot, 1);
  check = std::find_if(report.checks.begin(), report.checks.end(), is_d010);
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Warning);
  EXPECT_EQ(check->message, "Typo learning store was rebuilt from a corrupt file");
  details = j::Parse(check->details_json);
  ASSERT_TRUE(details);
  EXPECT_EQ(details->GetBool("typo_store_rebuilt"), true);

  snapshot.learning_store_legacy_retained = true;
  report = diag::EvaluateSnapshot(snapshot, 1);
  check = std::find_if(report.checks.begin(), report.checks.end(), is_d010);
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Warning);
  EXPECT_EQ(check->message, "Legacy learning store cleanup is pending");

  snapshot.learning_store_valid = false;
  report = diag::EvaluateSnapshot(snapshot, 1);
  check = std::find_if(report.checks.begin(), report.checks.end(), is_d010);
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Error);
}

TEST(DiagnosticsTest, OptionalComDisplayNameIsWarningOnlyWhenRequiredRegistrationMatches) {
  diag::Snapshot snapshot;
  snapshot.com_registration_matches = true;
  snapshot.com_registration_optional_missing = true;
  auto report = diag::EvaluateSnapshot(snapshot, 1);
  auto check = std::find_if(report.checks.begin(), report.checks.end(),
                            [](const auto& item) { return item.id == "D-002"; });
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Warning);

  snapshot.com_registration_matches = false;
  report = diag::EvaluateSnapshot(snapshot, 1);
  check = std::find_if(report.checks.begin(), report.checks.end(),
                       [](const auto& item) { return item.id == "D-002"; });
  ASSERT_NE(check, report.checks.end());
  EXPECT_EQ(check->status, diag::Status::Error);
}

TEST(DiagnosticsTest, CrashSummaryIncludesOnlyManagedRegularDumpMetadata) {
  const auto directory = UniqueTempDirectory("azookey-diag-crashes-");
  std::error_code ec;
  const auto managed = directory / "azookey-host-20260927T120000Z-123.dmp";
  std::ofstream(managed, std::ios::binary) << "private dump contents";
  std::ofstream(directory / "other-host-20260927T120000Z-123.dmp") << "unmanaged";
  std::filesystem::create_directory(directory / "azookey-settings-20260927T120000Z-456.dmp", ec);
  const auto linked = directory / "azookey-settings-20260927T120001Z-456.dmp";
  std::filesystem::create_symlink(managed, linked, ec);

  diag::ProbeResult result;
  result.crashes_directory = directory;
  const auto entries = diag::BuildCollectionEntries(result);
  const auto summary = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
    return entry.name == "crash-summary.txt";
  });
  ASSERT_NE(summary, entries.end());
  EXPECT_NE(summary->content.find("Managed crash dumps: 1"), std::string::npos);
  EXPECT_NE(summary->content.find("Total size (bytes): 21"), std::string::npos);
  EXPECT_NE(summary->content.find("azookey-host-20260927T120000Z-123.dmp"), std::string::npos);
  EXPECT_NE(summary->content.find(".dmp\t21\t"), std::string::npos);
  EXPECT_NE(summary->content.find("Z\n"), std::string::npos);
  EXPECT_EQ(summary->content.find("private dump contents"), std::string::npos);
  EXPECT_EQ(summary->content.find("other-host"), std::string::npos);
  EXPECT_EQ(summary->content.find("azookey-settings"), std::string::npos);
  EXPECT_EQ(summary->content.find(directory.string()), std::string::npos);

  std::filesystem::remove_all(directory, ec);
}

TEST(DiagnosticsTest, CrashSummaryDistinguishesMissingDirectoryAndNoManagedDumps) {
  const auto parent = UniqueTempDirectory("azookey-diag-empty-crashes-");
  const auto directory = parent / "crashes";
  std::error_code ec;
  diag::ProbeResult result;
  result.crashes_directory = directory;
  auto entries = diag::BuildCollectionEntries(result);
  EXPECT_EQ(entries.back().content, "No azooKey crash dump directory was found.\n");

  ASSERT_TRUE(std::filesystem::create_directories(directory));
  entries = diag::BuildCollectionEntries(result);
  EXPECT_EQ(entries.back().content, "No azooKey managed crash dumps were found.\n");
  std::filesystem::remove_all(parent, ec);
}

TEST(DiagnosticsTest, UserDictionaryProbeMatchesRuntimeInvalidEntryTolerance) {
  const auto dictionary_path = TempPath("azookey-diag-user-dictionary-skipped.json");
  {
    std::ofstream output(dictionary_path);
    output << R"({"version":1,"entries":[{"word":"単語","ruby":"たんご"},{"word":42}]})";
  }

  uint64_t entries = 0;
  uint64_t skipped_entries = 0;
  EXPECT_TRUE(diag::ProbeUserDictionaryFile(dictionary_path, &entries, &skipped_entries));
  EXPECT_EQ(entries, 1);
  EXPECT_EQ(skipped_entries, 1);

  std::error_code ec;
  std::filesystem::remove(dictionary_path, ec);
}

TEST(DiagnosticsTest, LogsProbeUsesRuntimeLoggerPathAndRepairCreatesDirectory) {
  EXPECT_EQ(diag::RuntimeLogsDirectory(),
            azookey::logging::RuntimeLoggerOptionsFromEnvironment("diagnostics").logs_directory);

  const auto logs_directory = TempPath("azookey-diag-repair-logs");
  std::error_code ec;
  std::filesystem::remove_all(logs_directory, ec);
  EXPECT_FALSE(diag::ProbeLogsDirectory(logs_directory));
  std::string error;
  EXPECT_TRUE(diag::RepairLogsDirectory(logs_directory, &error)) << error;
  const auto stale_probe = logs_directory / ".azookey-diag-write-probe-stale.tmp";
  const auto fresh_probe = logs_directory / ".azookey-diag-write-probe-fresh.tmp";
  std::ofstream(stale_probe) << "stale";
  std::ofstream(fresh_probe) << "fresh";
  std::filesystem::last_write_time(
      stale_probe, std::filesystem::file_time_type::clock::now() - std::chrono::hours(48));
  EXPECT_TRUE(diag::ProbeLogsDirectory(logs_directory));
  EXPECT_FALSE(std::filesystem::exists(stale_probe));
  EXPECT_TRUE(std::filesystem::exists(fresh_probe));
  std::filesystem::remove_all(logs_directory, ec);
}

TEST(DiagnosticsTest, RepairRunsRegistrationOnceAndRechecksEveryRepairableItem) {
  diag::Snapshot before_snapshot;
  diag::Snapshot after_snapshot;
  after_snapshot.tip_path_registered = true;
  after_snapshot.tip_path_exists = true;
  after_snapshot.tip_bitness_matches = true;
  after_snapshot.com_registration_matches = true;
  after_snapshot.language_profile_registered = true;
  after_snapshot.logs_directory_writable = true;

  diag::ProbeResult before;
  before.report = diag::EvaluateSnapshot(before_snapshot, 1);
  before.logs_directory = TempPath("azookey-diag-hook-logs");
  diag::ProbeResult after;
  after.report = diag::EvaluateSnapshot(after_snapshot, 2);
  after.logs_directory = before.logs_directory;

  int probes = 0;
  int registration_repairs = 0;
  int logs_repairs = 0;
  diag::RepairHooks hooks;
  hooks.probe_system = [&] { return probes++ == 0 ? before : after; };
  hooks.repair_registration = [&](const diag::ProbeResult&) {
    ++registration_repairs;
    return diag::RepairOperationResult{diag::RepairStatus::Succeeded, "registration refreshed"};
  };
  hooks.repair_logs_directory = [&](const std::filesystem::path&) {
    ++logs_repairs;
    return diag::RepairOperationResult{diag::RepairStatus::Succeeded, "logs created"};
  };

  const auto repair = diag::RepairSystem(hooks);
  EXPECT_EQ(probes, 2);
  EXPECT_EQ(registration_repairs, 1);
  EXPECT_EQ(logs_repairs, 1);
  ASSERT_EQ(repair.repairs.size(), 4U);
  EXPECT_TRUE(std::all_of(repair.repairs.begin(), repair.repairs.end(), [](const auto& item) {
    return item.status == diag::RepairStatus::Succeeded &&
           item.before_status == diag::Status::Error && item.after_status == diag::Status::Ok;
  }));
  EXPECT_TRUE(diag::RepairReportSucceeded(repair));
  const auto json = j::Parse(diag::SerializeRepairReport(repair));
  ASSERT_TRUE(json.has_value());
  EXPECT_EQ(json->GetBool("probe_failed"), false);
  ASSERT_NE(json->GetArray("checks"), nullptr);
  EXPECT_TRUE(json->GetString("status").has_value());
  ASSERT_NE(json->GetArray("repairs"), nullptr);
  EXPECT_EQ(json->GetArray("repairs")->size(), 4U);
}

TEST(DiagnosticsTest, RepairSkipsOptionalComDisplayNameWarning) {
  diag::Snapshot snapshot;
  snapshot.tip_path_registered = true;
  snapshot.tip_path_exists = true;
  snapshot.tip_bitness_matches = true;
  snapshot.com_registration_matches = true;
  snapshot.com_registration_optional_missing = true;
  snapshot.language_profile_registered = true;
  snapshot.logs_directory_writable = true;
  diag::ProbeResult probe;
  probe.report = diag::EvaluateSnapshot(snapshot, 1);

  int registration_repairs = 0;
  diag::RepairHooks hooks;
  hooks.probe_system = [&] { return probe; };
  hooks.repair_registration = [&](const diag::ProbeResult&) {
    ++registration_repairs;
    return diag::RepairOperationResult{diag::RepairStatus::PermissionDenied, "elevation required"};
  };
  const auto repair = diag::RepairSystem(hooks);
  EXPECT_EQ(registration_repairs, 0);
  ASSERT_EQ(repair.repairs.size(), 4U);
  EXPECT_EQ(repair.repairs[1].before_status, diag::Status::Warning);
  EXPECT_EQ(repair.repairs[1].after_status, diag::Status::Warning);
  EXPECT_EQ(repair.repairs[1].status, diag::RepairStatus::NotNeeded);
  EXPECT_TRUE(diag::RepairReportSucceeded(repair));
}

TEST(DiagnosticsTest, RepairClearsRequiredComErrorWhenOnlyOptionalWarningRemains) {
  diag::Snapshot snapshot;
  snapshot.tip_path_registered = true;
  snapshot.tip_path_exists = true;
  snapshot.tip_bitness_matches = true;
  snapshot.language_profile_registered = true;
  snapshot.logs_directory_writable = true;
  diag::Snapshot repaired_snapshot = snapshot;
  repaired_snapshot.com_registration_matches = true;
  repaired_snapshot.com_registration_optional_missing = true;
  diag::ProbeResult before;
  before.report = diag::EvaluateSnapshot(snapshot, 1);
  diag::ProbeResult after;
  after.report = diag::EvaluateSnapshot(repaired_snapshot, 2);

  int probes = 0;
  int registration_repairs = 0;
  diag::RepairHooks hooks;
  hooks.probe_system = [&] { return probes++ == 0 ? before : after; };
  hooks.repair_registration = [&](const diag::ProbeResult&) {
    ++registration_repairs;
    return diag::RepairOperationResult{diag::RepairStatus::Succeeded, "registration refreshed"};
  };
  const auto repair = diag::RepairSystem(hooks);
  EXPECT_EQ(registration_repairs, 1);
  ASSERT_EQ(repair.repairs.size(), 4U);
  EXPECT_EQ(repair.repairs[1].before_status, diag::Status::Error);
  EXPECT_EQ(repair.repairs[1].after_status, diag::Status::Warning);
  EXPECT_EQ(repair.repairs[1].status, diag::RepairStatus::Succeeded);
  EXPECT_TRUE(diag::RepairReportSucceeded(repair));
}

TEST(DiagnosticsTest, RepairIsIdempotentAndReportsPermissionDenial) {
  diag::Snapshot healthy_snapshot;
  healthy_snapshot.tip_path_registered = true;
  healthy_snapshot.tip_path_exists = true;
  healthy_snapshot.tip_bitness_matches = true;
  healthy_snapshot.com_registration_matches = true;
  healthy_snapshot.language_profile_registered = true;
  healthy_snapshot.logs_directory_writable = true;
  diag::ProbeResult healthy;
  healthy.report = diag::EvaluateSnapshot(healthy_snapshot, 1);

  bool repair_called = false;
  diag::RepairHooks idempotent_hooks;
  idempotent_hooks.probe_system = [&] { return healthy; };
  idempotent_hooks.repair_registration = [&](const diag::ProbeResult&) {
    repair_called = true;
    return diag::RepairOperationResult{};
  };
  idempotent_hooks.repair_logs_directory = [&](const std::filesystem::path&) {
    repair_called = true;
    return diag::RepairOperationResult{};
  };
  const auto idempotent = diag::RepairSystem(idempotent_hooks);
  EXPECT_FALSE(repair_called);
  EXPECT_TRUE(diag::RepairReportSucceeded(idempotent));
  EXPECT_TRUE(
      std::all_of(idempotent.repairs.begin(), idempotent.repairs.end(),
                  [](const auto& item) { return item.status == diag::RepairStatus::NotNeeded; }));

  diag::Snapshot broken_registration = healthy_snapshot;
  broken_registration.tip_path_registered = false;
  broken_registration.tip_path_exists = false;
  broken_registration.tip_bitness_matches = false;
  broken_registration.com_registration_matches = false;
  broken_registration.language_profile_registered = false;
  diag::ProbeResult broken;
  broken.report = diag::EvaluateSnapshot(broken_registration, 1);
  int probes = 0;
  diag::RepairHooks denied_hooks;
  denied_hooks.probe_system = [&] {
    ++probes;
    return broken;
  };
  denied_hooks.repair_registration = [](const diag::ProbeResult&) {
    return diag::RepairOperationResult{diag::RepairStatus::PermissionDenied, "elevation required"};
  };
  denied_hooks.repair_logs_directory = [](const std::filesystem::path&) {
    return diag::RepairOperationResult{};
  };
  const auto denied = diag::RepairSystem(denied_hooks);
  EXPECT_EQ(probes, 2);
  EXPECT_FALSE(diag::RepairReportSucceeded(denied));
  EXPECT_EQ(denied.repairs[0].status, diag::RepairStatus::PermissionDenied);
  EXPECT_EQ(denied.repairs[1].status, diag::RepairStatus::PermissionDenied);
  EXPECT_EQ(denied.repairs[2].status, diag::RepairStatus::PermissionDenied);
  EXPECT_EQ(denied.repairs[3].status, diag::RepairStatus::NotNeeded);
}

TEST(DiagnosticsTest, RepairReportsPostProbeFailureWithoutClaimingSuccess) {
  diag::Snapshot healthy_snapshot;
  healthy_snapshot.tip_path_registered = true;
  healthy_snapshot.tip_path_exists = true;
  healthy_snapshot.tip_bitness_matches = true;
  healthy_snapshot.com_registration_matches = true;
  healthy_snapshot.language_profile_registered = true;
  healthy_snapshot.logs_directory_writable = true;
  diag::ProbeResult healthy;
  healthy.report = diag::EvaluateSnapshot(healthy_snapshot, 1);

  int probes = 0;
  diag::RepairHooks hooks;
  hooks.probe_system = [&] {
    if (probes++ == 0) return healthy;
    throw std::runtime_error("post-probe failure");
  };
  const auto repair = diag::RepairSystem(hooks);
  EXPECT_TRUE(repair.probe_failed);
  EXPECT_FALSE(diag::RepairReportSucceeded(repair));
  EXPECT_TRUE(std::all_of(repair.repairs.begin(), repair.repairs.end(), [](const auto& item) {
    return item.status == diag::RepairStatus::NotNeeded && !item.after_status.has_value();
  }));
  const auto json = j::Parse(diag::SerializeRepairReport(repair));
  ASSERT_TRUE(json.has_value());
  EXPECT_EQ(json->GetBool("probe_failed"), true);
  const auto* repairs = json->GetArray("repairs");
  ASSERT_NE(repairs, nullptr);
  ASSERT_FALSE(repairs->empty());
  const auto* after_status = repairs->front().Find("after_status");
  ASSERT_NE(after_status, nullptr);
  EXPECT_TRUE(after_status->IsNull());
}

TEST(DiagnosticsTest, RepairReportsRegistrationRegressionAfterRollback) {
  diag::Snapshot before_snapshot;
  before_snapshot.tip_path_registered = true;
  before_snapshot.tip_path_exists = true;
  before_snapshot.tip_bitness_matches = true;
  before_snapshot.language_profile_registered = true;
  before_snapshot.logs_directory_writable = true;
  diag::ProbeResult before;
  before.report = diag::EvaluateSnapshot(before_snapshot, 1);

  diag::Snapshot after_snapshot;
  after_snapshot.logs_directory_writable = true;
  diag::ProbeResult after;
  after.report = diag::EvaluateSnapshot(after_snapshot, 2);

  int probes = 0;
  diag::RepairHooks hooks;
  hooks.probe_system = [&] { return probes++ == 0 ? before : after; };
  hooks.repair_registration = [](const diag::ProbeResult&) {
    return diag::RepairOperationResult{diag::RepairStatus::Failed, "regsvr32 failed"};
  };
  const auto repair = diag::RepairSystem(hooks);
  ASSERT_EQ(repair.repairs.size(), 4U);
  EXPECT_EQ(repair.repairs[0].status, diag::RepairStatus::Failed);
  EXPECT_EQ(repair.repairs[0].before_status, diag::Status::Ok);
  EXPECT_EQ(repair.repairs[0].after_status, diag::Status::Error);
  EXPECT_NE(repair.repairs[0].message.find("regressed"), std::string::npos);
  EXPECT_EQ(repair.repairs[1].status, diag::RepairStatus::Failed);
  EXPECT_EQ(repair.repairs[2].status, diag::RepairStatus::Failed);
  EXPECT_NE(repair.repairs[2].message.find("regressed"), std::string::npos);
  EXPECT_EQ(repair.repairs[3].status, diag::RepairStatus::NotNeeded);
}

TEST(DiagnosticsTest, EmbeddedSchemaAndDefaultSettingsStaySupported) {
  const auto sample =
      std::filesystem::path(AZOOKEY_TEST_SOURCE_DIR) / "settings/default-settings.sample.json";
  EXPECT_TRUE(diag::EmbeddedSettingsSchemaUsesOnlySupportedKeywords());
  EXPECT_TRUE(diag::ProbeSettingsFile(sample));
}

TEST(DiagnosticsTest, EmbeddedSettingsSchemaValidatesCanonicalBenchmarkHistoryWithoutWriting) {
  const auto directory = UniqueTempDirectory("azookey-diag-benchmark-history-");
  const auto path = directory / "settings.json";
  const auto parsed =
      j::Parse(R"({"path":"C:/models/model.gguf","completedAt":"2026-10-10T10:00:00Z",
    "backend":"cpu","status":"success","p50_ms":1,"p95_ms":2,"p99_ms":3,"load_ms":4,
    "rss_mb":5,"vram_mb":null,"iterations_completed":6,"error":null})");
  ASSERT_TRUE(parsed && parsed->IsObject());
  const auto canonical = parsed->AsObject();
  const auto probe = [&](const j::Array& rows, bool expected) {
    j::Object model;
    model["benchmarkHistory"] = j::Value(rows);
    j::Object root;
    root["model"] = j::Value(std::move(model));
    const auto original = j::Stringify(j::Value(std::move(root)));
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << original;
    }
    EXPECT_EQ(diag::ProbeSettingsFile(path), expected) << original;
    std::ifstream in(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), original);
  };
  probe({}, true);
  probe(j::Array(7, j::Value(canonical)), true);
  probe(j::Array(8, j::Value(canonical)), false);
  probe({j::Value(1.0)}, false);
  for (const auto* model_path :
       {"C:\\models\\model.gguf", "\\\\server\\models\\model.gguf", "/models/model.gguf"}) {
    auto row = canonical;
    row["path"] = j::Value(model_path);
    row["completedAt"] = j::Value("2024-02-29T23:59:59Z");
    row["iterations_completed"] = j::Value(4294967295.0);
    probe({j::Value(std::move(row))}, true);
  }
  for (const auto* status : {"success", "timeout", "error"}) {
    auto row = canonical;
    row["status"] = j::Value(status);
    row["vram_mb"] = j::Value(0.0);
    row["error"] = j::Value("load_failed");
    probe({j::Value(std::move(row))}, true);
  }
  for (const auto& [key, unused] : canonical) {
    auto row = canonical;
    row.erase(key);
    probe({j::Value(std::move(row))}, false);
  }
  for (const auto* key : {"p50_ms", "p95_ms", "p99_ms", "load_ms", "rss_mb", "vram_mb"}) {
    auto row = canonical;
    row[key] = j::Value(-1.0);
    probe({j::Value(std::move(row))}, false);
  }
  for (const auto* timestamp : {"2026-02-30T10:00:00Z", "2026-10-10T24:00:00Z",
                                "2026-10-10T10:00:00+00:00", "2026-10-10T10:00:00.001Z"}) {
    auto row = canonical;
    row["completedAt"] = j::Value(timestamp);
    probe({j::Value(std::move(row))}, false);
  }
  for (const auto* model_path : {"", "model.gguf", "C:model.gguf"}) {
    auto row = canonical;
    row["path"] = j::Value(model_path);
    probe({j::Value(std::move(row))}, false);
  }
  for (const double iterations : {-1.0, 4294967296.0}) {
    auto row = canonical;
    row["iterations_completed"] = j::Value(iterations);
    probe({j::Value(std::move(row))}, false);
  }
  for (const auto& [key, invalid] : j::Object{{"backend", j::Value("auto")},
                                              {"status", j::Value("unknown")},
                                              {"iterations_completed", j::Value(0.5)},
                                              {"error", j::Value(true)},
                                              {"vram_mb", j::Value("unknown")},
                                              {"extra", j::Value(true)}}) {
    auto row = canonical;
    row[key] = invalid;
    probe({j::Value(std::move(row))}, false);
  }
  std::filesystem::remove_all(directory);
}

TEST(DiagnosticsTest, EmbeddedSettingsSchemaRejectsUnknownAndOutOfRangeInferenceSettings) {
  const auto path = TempPath("azookey_diagnostics_inference_settings.json");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << R"({"unknownInferenceSetting":1})";
  }
  EXPECT_FALSE(diag::ProbeSettingsFile(path));

  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << R"({"inferenceThreads":9,"maxCandidates":33,"maxContextLength":31})";
  }
  EXPECT_FALSE(diag::ProbeSettingsFile(path));

  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << R"({"inferenceThreads":8,"maxCandidates":32,"maxContextLength":30})";
  }
  EXPECT_TRUE(diag::ProbeSettingsFile(path));
  std::filesystem::remove(path);
}

diag::Status SettingsCheckStatus(bool settings_valid, bool settings_missing,
                                 bool settings_migration_available = false) {
  diag::Snapshot snapshot;
  snapshot.settings_valid = settings_valid;
  snapshot.settings_missing = settings_missing;
  snapshot.settings_migration_available = settings_migration_available;
  const auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto check = std::find_if(report.checks.begin(), report.checks.end(),
                                  [](const auto& item) { return item.id == "D-012"; });
  if (check == report.checks.end()) throw std::runtime_error("D-012 check is missing");
  return check->status;
}

TEST(DiagnosticsTest, LegacyBenchmarkHistoryIsErrorAndProbeLeavesFileUnchanged) {
  const auto directory = UniqueTempDirectory("azookey-diag-legacy-benchmark-history-");
  const auto path = directory / "settings.json";
  const auto probe = [&](const std::string& text, bool expected_valid) {
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << text;
    }
    const bool valid = diag::ProbeSettingsFile(path);
    EXPECT_EQ(valid, expected_valid) << text;
    EXPECT_EQ(SettingsCheckStatus(valid, false),
              expected_valid ? diag::Status::Ok : diag::Status::Error);
    MockDpapiCrypto crypto;
    EXPECT_EQ(diag::ProbeDpapiSettingsJson(text, crypto),
              expected_valid ? diag::DpapiState::NotRequired : diag::DpapiState::Unavailable);
    std::ifstream in(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), text);
  };
  for (const auto* identifier : {"model", "model_path", "path"}) {
    probe(std::string(R"({"model":{"benchmarkHistory":[{")") + identifier +
              R"(":"legacy.gguf","backend":"cpu","p50_ms":1}]}})",
          false);
  }
  probe(
      R"({"model":{"benchmarkHistory":[{"path":"C:/models/legacy.gguf","backend":"cpu","status":"error","p50_ms":null,"p95_ms":1,"p99_ms":2,"load_ms":3,"rss_mb":4,"vram_mb":null,"iterations_completed":0,"error":null}]}})",
      false);
  probe(
      R"({"model":{"benchmarkHistory":[{"model":"legacy"},{"path":"C:/models/new.gguf","completedAt":"2026-10-10T10:00:00Z","backend":"cpu","status":"success","p50_ms":0,"p95_ms":0,"p99_ms":0,"load_ms":0,"rss_mb":0,"vram_mb":null,"iterations_completed":0,"error":null}]}})",
      false);
  probe(R"({"model":{"benchmarkHistory":[]}})", true);
  probe(R"({"maxCandidates":99,"model":{"benchmarkHistory":[{"model":"legacy"}]}})", false);
  probe(R"({"unknownSetting":true,"model":{"benchmarkHistory":[{"model":"legacy"}]}})", false);
  probe(R"({"model":{"selectedPath":42,"benchmarkHistory":[{"model":"legacy"}]}})", false);
  std::filesystem::remove_all(directory);
}

TEST(DiagnosticsTest, BackwardCompatibleSettingsAreOkAndProbeLeavesFileUnchanged) {
  const auto directory = UniqueTempDirectory("azookey-diag-compatible-settings-");
  const auto path = directory / "settings.json";
  const std::string text = R"({"backendPreference":"directml","epPreference":"npu",)"
                           R"("promptPrefixByApp":{"Code.exe":"code"},"aiBackend":"openai",)"
                           R"("openAiApiKey":"plaintext-key"})";
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
  }
  const bool valid = diag::ProbeSettingsFile(path);
  EXPECT_TRUE(valid);
  EXPECT_EQ(SettingsCheckStatus(valid, false), diag::Status::Ok);
  std::ifstream in(path, std::ios::binary);
  EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), text);
  in.close();
  EXPECT_EQ(SettingsCheckStatus(true, true), diag::Status::Ok);
  std::filesystem::remove_all(directory);
}

TEST(DiagnosticsTest, UnregisteredLegacyLookingSettingsAreErrorNotWarning) {
  const auto directory = UniqueTempDirectory("azookey-diag-unregistered-settings-");
  const auto path = directory / "settings.json";
  for (const char* text :
       {R"({"schemaVersion":1,"backendPreference":"auto"})",
        R"({"settings":{"backendPreference":"auto"}})", R"({"backendPreference":"directml")"}) {
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << text;
    }
    const bool valid = diag::ProbeSettingsFile(path);
    EXPECT_FALSE(valid) << text;
    EXPECT_EQ(SettingsCheckStatus(valid, false), diag::Status::Error) << text;
  }
  std::filesystem::remove_all(directory);
}

// diagnostics-compat-spec section 12.2.1 registers this key as an older format.
TEST(DiagnosticsTest, RetiredAppDictionaryKeyIsWarningAndProbeLeavesFileUnchanged) {
  const auto directory = UniqueTempDirectory("azookey-diag-retired-dictionary-key-");
  const auto path = directory / "settings.json";
  MockDpapiCrypto crypto;
  const auto probe = [&](const std::string& text, diag::Status expected) {
    SCOPED_TRACE(text);
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << text;
    }
    bool migration_available = expected != diag::Status::Warning;
    const bool valid = diag::ProbeSettingsFile(path, &migration_available);
    EXPECT_EQ(valid, expected != diag::Status::Error);
    EXPECT_EQ(migration_available, expected == diag::Status::Warning);
    EXPECT_EQ(SettingsCheckStatus(valid, false, migration_available), expected);
    std::ifstream in(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), text);
  };
  probe(R"({"dictionary":{"appSpecificDictionaryEnabled":true}})", diag::Status::Warning);
  probe(R"({"logLevel":"warn","dictionary":{"sudachiEnabled":false,)"
        R"("appSpecificDictionaryEnabled":false}})",
        diag::Status::Warning);
  probe(R"({"dictionary":{"sudachiEnabled":false}})", diag::Status::Ok);
  // Never valid under the schema that had the key, or invalid beside it.
  probe(R"({"dictionary":{"appSpecificDictionaryEnabled":0}})", diag::Status::Error);
  probe(R"({"dictionary":{"appSpecificDictionaryEnabled":true,"unknown":true}})",
        diag::Status::Error);
  probe(R"({"maxCandidates":99,"dictionary":{"appSpecificDictionaryEnabled":true}})",
        diag::Status::Error);
  probe(R"({"appSpecificDictionaryEnabled":true})", diag::Status::Error);

  // The checks that read the other settings still see them (D-014 here).
  EXPECT_EQ(
      diag::ProbeDpapiSettingsJson(R"({"privacy":{"externalAiConsent":true},"aiBackend":"openai",)"
                                   R"("dictionary":{"appSpecificDictionaryEnabled":true}})",
                                   crypto),
      diag::DpapiState::MissingKey);

  diag::Snapshot snapshot;
  snapshot.settings_missing = false;
  snapshot.settings_migration_available = true;
  const auto report = diag::EvaluateSnapshot(snapshot, 1);
  const auto check = std::find_if(report.checks.begin(), report.checks.end(),
                                  [](const auto& item) { return item.id == "D-012"; });
  ASSERT_NE(check, report.checks.end());
  const auto details = j::Parse(check->details_json);
  ASSERT_TRUE(details);
  EXPECT_EQ(details->GetBool("valid"), true);
  EXPECT_EQ(details->GetBool("legacy_format"), true);
  std::filesystem::remove_all(directory);
}

TEST(DiagnosticsTest, GgufModelVerdictMatchesTheModelListing) {
  const auto path = TempPath("azookey-diag-model.gguf");
  const auto verdict = [&path](const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return diag::ProbeModelPath(path);
  };
  const auto header = [](char version, char tensor_count) {
    std::string out = "GGUF";
    out += {version, 0, 0, 0, tensor_count, 0, 0, 0, 0, 0, 0, 0};
    out.append(8, '\0');  // No key-value pairs.
    return out;
  };
  std::string valid = header(3, 1);
  valid[16] = 1;  // One key-value pair, which the file ends before.

  EXPECT_TRUE(verdict(valid));
  EXPECT_FALSE(verdict(header(1, 1)));        // unsupported_version
  EXPECT_FALSE(verdict(valid.substr(0, 8)));  // truncated_header
  EXPECT_FALSE(verdict(header(3, 0)));        // invalid_header
  EXPECT_FALSE(verdict(header(3, 1)));        // missing_metadata
  std::filesystem::remove(path);
}

TEST(DiagnosticsTest, SelectedModelLinkIsJudgedByItsTarget) {
  const auto target = TempPath("azookey-diag-link-target.bin");
  const auto link = TempPath("azookey-diag-link.gguf");
  std::filesystem::remove(target);
  std::filesystem::remove(link);
  std::error_code ec;
  std::filesystem::create_symlink(target, link, ec);
  if (ec) GTEST_SKIP() << "cannot create a symbolic link: " << ec.message();
  EXPECT_FALSE(diag::ProbeModelPath(link));  // Dangling.

  // A version 3 header whose only key-value pair the file ends before.
  std::string header = "GGUF";
  header += {3, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
  std::ofstream(target, std::ios::binary)
      .write(header.data(), static_cast<std::streamsize>(header.size()));
  EXPECT_TRUE(diag::ProbeModelPath(link));

  header[4] = 1;
  std::ofstream(target, std::ios::binary | std::ios::trunc)
      .write(header.data(), static_cast<std::streamsize>(header.size()));
  EXPECT_FALSE(diag::ProbeModelPath(link));
  std::filesystem::remove(link);
  std::filesystem::remove(target);
}

TEST(DiagnosticsTest, OnnxModelVerdictMatchesTheModelListing) {
  const auto root = TempPath("azookey-diag-onnx");
  const auto link = TempPath("azookey-diag-onnx-link");
  std::filesystem::remove_all(root);
  std::filesystem::remove(link);
  std::filesystem::create_directories(root);
  std::ofstream(root / "genai_config.json") << R"({"model":{"decoder":{"filename":"model.onnx"}}})";
  std::ofstream(root / "model.onnx") << "onnx";
  EXPECT_FALSE(diag::ProbeModelPath(root));  // missing_tokenizer
  std::ofstream(root / "tokenizer.json") << "{}";
  EXPECT_TRUE(diag::ProbeModelPath(root));

  std::error_code ec;
  std::filesystem::create_directory_symlink(root, link, ec);
  if (!ec) {
    EXPECT_TRUE(diag::ProbeModelPath(link));  // A selected link is followed.
    std::filesystem::remove(link);
  }
  std::filesystem::remove_all(root);
  if (ec) GTEST_SKIP() << "cannot create a symbolic link: " << ec.message();
}

}  // namespace
