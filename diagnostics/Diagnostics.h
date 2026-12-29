#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/ipc/Payloads.h"

namespace azookey::learning {
class ByteCrypto;
}

namespace azookey::diagnostics {

enum class Status {
  Ok,
  Warning,
  Error,
};

enum class DpapiState {
  NotRequired,
  MissingKey,
  Plaintext,
  Decrypted,
  DecryptFailed,
  Unavailable,
};

enum class AppProcessArchitecture {
  Unknown,
  X86,
  X64,
  Other,
};

// PE IMAGE_FILE_MACHINE values; keep the classifier available on non-Windows builds.
inline constexpr uint16_t kProcessMachineUnknown = 0x0000;
inline constexpr uint16_t kProcessMachineX86 = 0x014c;
inline constexpr uint16_t kProcessMachineX64 = 0x8664;
inline constexpr uint16_t kProcessMachineArm64 = 0xaa64;

// resolved_machine is ProcessMachineTypeInfo when ARM64 makes IsWow64Process2 ambiguous.
AppProcessArchitecture ClassifyAppProcessArchitecture(uint16_t process_machine,
                                                      uint16_t native_machine,
                                                      std::optional<uint16_t> resolved_machine);

struct ForegroundAppInfo {
  bool has_window{false};
  bool process_opened{false};
  AppProcessArchitecture architecture{AppProcessArchitecture::Unknown};
  std::optional<bool> app_container;
};

enum class AppCompatibilityReason {
  ContextUnverified,
  NoForegroundWindow,
  ProcessUnavailable,
  ArchitectureUnknown,
  ContainerUnknown,
  X86,
  UnsupportedArchitecture,
  AppContainer,
};

struct Check {
  std::string id;
  std::string name;
  Status status{Status::Ok};
  std::string message;
  std::string details_json{"{}"};
};

struct Report {
  Status status{Status::Ok};
  uint64_t timestamp_ms{};
  std::vector<Check> checks;
};

struct Snapshot {
  bool tip_path_registered{false};
  bool tip_path_exists{false};
  bool tip_bitness_matches{false};
  std::string tip_path;
  bool com_registration_matches{false};
  bool com_registration_optional_missing{false};
  bool language_profile_registered{false};
  bool host_running{false};
  bool handshake_ok{false};
  bool ping_responded{false};
  uint64_t ping_rtt_ms{};
  bool model_enabled{true};
  std::string selected_model_path;
  bool selected_model_exists{false};
  bool selected_model_valid{false};
  bool settings_valid{true};
  bool settings_missing{true};
  // A registered older format (diagnostics-compat-spec section 12.2.1); settings_valid is true.
  bool settings_migration_available{false};
  DpapiState dpapi_state{DpapiState::NotRequired};
  bool learning_store_valid{true};
  bool learning_store_migration_available{false};
  bool learning_store_legacy_retained{false};
  bool user_dict_valid{true};
  uint64_t learning_entries{};
  uint64_t user_dict_entries{};
  uint64_t user_dict_skipped_entries{};
  bool logs_directory_writable{false};
  ForegroundAppInfo foreground_app;
  std::optional<ipc::QueryDiagnosticsPayload> host_diagnostics;
};

struct ProbeResult {
  Report report;
  std::filesystem::path settings_path;
  std::filesystem::path tip_path;
  std::filesystem::path logs_directory;
  std::filesystem::path crashes_directory;
  std::string host_health_json;
  std::string ipc_ping_json;
};

enum class PreflightStatus { Ok, Ng, Unknown };

struct PreflightSnapshot {
  bool foreground_window{false};
  std::optional<bool> tip_active;
  std::optional<uintptr_t> imm_open_result;
  std::optional<bool> tip_log_enabled;
  bool cli_log_enabled{false};
  std::optional<ipc::QueryDiagnosticsPayload> host_diagnostics;
};

struct PreflightReport {
  PreflightStatus status{PreflightStatus::Unknown};
  uint64_t timestamp_ms{};
  bool foreground_window{false};
  PreflightStatus tip_active{PreflightStatus::Unknown};
  PreflightStatus ime_open{PreflightStatus::Unknown};
  PreflightStatus tip_log_enabled{PreflightStatus::Unknown};
  PreflightStatus cli_log_enabled{PreflightStatus::Unknown};
  PreflightStatus host_status{PreflightStatus::Unknown};
  std::optional<std::string> fallback_state;
  std::optional<bool> model_loaded;
};

enum class RepairStatus {
  Succeeded,
  Failed,
  NotNeeded,
  PermissionDenied,
};

struct RepairOperationResult {
  RepairStatus status{RepairStatus::Failed};
  std::string message;
};

struct RepairResult {
  std::string id;
  RepairStatus status{RepairStatus::Failed};
  Status before_status{Status::Error};
  std::optional<Status> after_status;
  std::string message;
};

struct RepairReport {
  Report report;
  std::vector<RepairResult> repairs;
  bool probe_failed{false};
};

struct RepairHooks {
  std::function<ProbeResult()> probe_system;
  std::function<RepairOperationResult(const ProbeResult&)> repair_registration;
  std::function<RepairOperationResult(const std::filesystem::path&)> repair_logs_directory;
};

struct ArchiveEntry {
  std::string name;
  std::string content;
};

Report EvaluateSnapshot(const Snapshot& snapshot, uint64_t timestamp_ms);
std::string SerializeReport(const Report& report);
std::string StatusName(Status status);
ForegroundAppInfo ProbeForegroundApp();
AppCompatibilityReason ClassifyAppCompatibility(const ForegroundAppInfo& info);
std::string_view AppCompatibilityReasonName(AppCompatibilityReason reason);

ProbeResult ProbeSystem();
PreflightReport EvaluatePreflight(const PreflightSnapshot& snapshot, uint64_t timestamp_ms);
PreflightReport ProbePreflight();
std::string SerializePreflightReport(const PreflightReport& report);
RepairReport RepairSystem();
RepairReport RepairSystem(const RepairHooks& hooks);
std::string SerializeRepairReport(const RepairReport& report);
std::string RepairStatusName(RepairStatus status);
bool RepairReportSucceeded(const RepairReport& report);

bool ProbeSettingsFile(const std::filesystem::path& path, bool* migration_available = nullptr);
// The D-008 verdict for a selected model file or directory.
bool ProbeModelPath(const std::filesystem::path& path);
DpapiState ProbeDpapiSettingsJson(std::string_view settings_json,
                                  const learning::ByteCrypto& crypto);
bool ProbeLearningStoreFile(const std::filesystem::path& path, uint64_t* entries,
                            bool* migration_available = nullptr, bool* legacy_retained = nullptr);
bool ProbeUserDictionaryFile(const std::filesystem::path& path, uint64_t* entries,
                             uint64_t* skipped_entries);
bool EmbeddedSettingsSchemaUsesOnlySupportedKeywords();
std::filesystem::path RuntimeLogsDirectory();
bool ProbeLogsDirectory(const std::filesystem::path& path);
bool RepairLogsDirectory(const std::filesystem::path& path, std::string* error);

std::string RedactSettingsJson(std::string_view json);
std::string RedactFreeText(std::string text);
std::vector<ArchiveEntry> BuildCollectionEntries(const ProbeResult& result);
bool WriteZip(const std::filesystem::path& output, const std::vector<ArchiveEntry>& entries,
              std::string* error);

}  // namespace azookey::diagnostics
