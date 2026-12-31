#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include "StderrPipeWriter.h"
#ifdef AZOOKEY_HOST_PROCESS_TEST_MODEL_LOG_FLOOD
#include <future>

#include "ModelDiagnostics.h"
#endif
#else
#include <signal.h>
#endif

#include "azookey/core/CommandLine.h"
#include "azookey/core/CrashReporting.h"
#include "azookey/core/EtwLogger.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/AiBackend.h"
#include "azookey/host/BackendSelector.h"
#include "azookey/host/CatalogFetchService.h"
#include "azookey/host/CatalogModelMatcher.h"
#include "azookey/host/Dispatcher.h"
#include "azookey/host/HostArgs.h"
#include "azookey/host/HostStartup.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/LookupCli.h"
#include "azookey/host/ModelBenchmarkWorker.h"
#include "azookey/host/ModelsCli.h"
#include "azookey/host/NeologdPack.h"
#include "azookey/host/NewWordsCli.h"
#include "azookey/host/PowerLanePolicy.h"
#include "azookey/host/PowerStatusWatcher.h"
#include "azookey/host/RequestScheduler.h"
#include "azookey/host/SettingsStore.h"
#include "azookey/host/TrendingWordFetcher.h"
#include "azookey/host/UpdateChecker.h"
#include "azookey/host/UpdateFetchService.h"
#include "azookey/host/UpdateToast.h"
#include "azookey/host/UserDataPaths.h"
#include "azookey/host/UserDictCli.h"
#include "azookey/ipc/HandshakeToken.h"
#include "azookey/ipc/Messages.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/FileLock.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/RerankerTraceStore.h"
#include "azookey/learning/UserDictionary.h"
#include "azookey/logging/RuntimeLogger.h"

namespace {

struct EtwRegistration {
  EtwRegistration() { azookey::core::EtwLogger::Register(); }
  ~EtwRegistration() { azookey::core::EtwLogger::Unregister(); }
};

struct CrashRegistration {
  ~CrashRegistration() { azookey::core::CrashReporting::Shutdown(); }
};

azookey::logging::RuntimeLogSafeText SafeLogText(std::string value) {
  return azookey::logging::RuntimeLogSafeText(std::move(value));
}

void LogBusinessOutcome(azookey::logging::RuntimeLogger& logger,
                        azookey::logging::RuntimeLogLevel level, std::string_view event,
                        std::string result) {
  if (result == "error") {
    logger.Log(level, event,
               {{"result", SafeLogText("error")}, {"error_code", SafeLogText("business")}});
  } else {
    logger.Log(level, event, {{"result", SafeLogText(std::move(result))}});
  }
}

// Logs what store.Load() returned. It returns false both when nothing has been written yet and when
// a file could not be read; only the latter blocks the saves.
void LogLearningLoad(azookey::logging::RuntimeLogger& logger, std::string_view event,
                     const azookey::learning::LearningStore& store, bool loaded) {
  const bool failed = !loaded && store.save_blocked();
  LogBusinessOutcome(
      logger,
      failed ? azookey::logging::RuntimeLogLevel::Warn : azookey::logging::RuntimeLogLevel::Info,
      event, loaded ? "ok" : (failed ? "error" : "missing"));
}

// Shares the engine and log with the neologd pack worker until main leaves scope on any
// return path. The worker is detached so a slow download never delays shutdown.
struct NeologdPackSink {
  std::mutex mutex;
  azookey::host::InferenceEngine* engine{nullptr};
  azookey::logging::RuntimeLogger* log{nullptr};
  // Shared with every Dispatcher for QueryDiagnostics; outlives main's scope.
  std::shared_ptr<azookey::host::NeologdLayerState> layer;
  // False under privacy.mode=offline; UpdateConfig also cancels a fetch in progress.
  std::atomic<bool> network_allowed{true};
};

class NeologdPackSinkGuard {
 public:
  explicit NeologdPackSinkGuard(std::shared_ptr<NeologdPackSink> sink) : sink_(std::move(sink)) {}
  ~NeologdPackSinkGuard() {
    std::lock_guard<std::mutex> lock(sink_->mutex);
    sink_->engine = nullptr;
    sink_->log = nullptr;
  }
  NeologdPackSinkGuard(const NeologdPackSinkGuard&) = delete;
  NeologdPackSinkGuard& operator=(const NeologdPackSinkGuard&) = delete;

 private:
  std::shared_ptr<NeologdPackSink> sink_;
};

// Stops a catalog fetch in progress and joins its thread when main leaves scope, before the
// engine and the log the fetch reports to go away; Dispatcher copies may still hold the service.
class CatalogFetchShutdownGuard {
 public:
  explicit CatalogFetchShutdownGuard(std::shared_ptr<azookey::host::CatalogFetchService> service)
      : service_(std::move(service)) {}
  ~CatalogFetchShutdownGuard() {
    if (service_) service_->Shutdown();
  }
  CatalogFetchShutdownGuard(const CatalogFetchShutdownGuard&) = delete;
  CatalogFetchShutdownGuard& operator=(const CatalogFetchShutdownGuard&) = delete;

 private:
  std::shared_ptr<azookey::host::CatalogFetchService> service_;
};

// DEV-1974: stops the update download before the log and the settings store it reads go away,
// whichever connection still holds the service.
class UpdateFetchShutdownGuard {
 public:
  explicit UpdateFetchShutdownGuard(std::shared_ptr<azookey::host::UpdateFetchService> service)
      : service_(std::move(service)) {}
  ~UpdateFetchShutdownGuard() {
    if (service_) service_->Shutdown();
  }
  UpdateFetchShutdownGuard(const UpdateFetchShutdownGuard&) = delete;
  UpdateFetchShutdownGuard& operator=(const UpdateFetchShutdownGuard&) = delete;

 private:
  std::shared_ptr<azookey::host::UpdateFetchService> service_;
};

// The autoUpdate settings the update download reads from its worker, kept current by the
// config reloads.
struct UpdateFetchSettings {
  std::atomic<bool> enabled{false};
  std::mutex mutex;
  std::string channel{"stable"};
};

// DEV-1597 (inline-english-candidate-spec section 4.8): registers the
// Confirmed AutoWord words the English dictionary lacks on a background
// thread, so the dictionary load and the writer lock waits never delay the
// start. Declared after the engine: the destructor stops it between words and
// joins it before the engine and the stores go away.
class EnglishBackfillWorker {
 public:
  explicit EnglishBackfillWorker(azookey::host::InferenceEngine& engine) : engine_(engine) {}
  ~EnglishBackfillWorker() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
  }
  EnglishBackfillWorker(const EnglishBackfillWorker&) = delete;
  EnglishBackfillWorker& operator=(const EnglishBackfillWorker&) = delete;

  void Start() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] {
      // Nothing it does is worth the Host: an allocation failure ends only
      // this pass, and the next start tries again.
      try {
        engine_.BackfillConfirmedEnglishWords([this] { return stop_.load(); });
      } catch (const std::exception&) {
      }
    });
  }

 private:
  azookey::host::InferenceEngine& engine_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

// Section 15.14: only a pack that passed every check reaches the layer, so a failed pack
// leaves neologd_lexicon in the missing-pack state.
void StartNeologdPackLoad(std::shared_ptr<NeologdPackSink> sink, std::filesystem::path packs_dir) {
  sink->layer->Set(azookey::ipc::kNeologdLayerLoading);
  std::thread([sink = std::move(sink), packs_dir = std::move(packs_dir)] {
    azookey::host::NeologdPackResult result;
    try {
      const auto parsed =
          azookey::host::ParseNeologdPackManifest(azookey::host::PinnedNeologdPackManifestJson());
      if (parsed.manifest) {
        azookey::host::HttpPackDownloader downloader;
        result = azookey::host::PrepareNeologdPack(
            *parsed.manifest, packs_dir, downloader,
            [network = sink.get()] { return network->network_allowed.load(); });
      } else {
        result.error = "invalid pinned manifest";
      }
    } catch (...) {
      result = {};
      result.error = "pack preparation failed";
    }
    std::lock_guard<std::mutex> lock(sink->mutex);
    if (!sink->engine || !sink->log) return;
    bool layer_reported = false;
    try {
      if (result.status == azookey::host::NeologdPackStatus::Ready &&
          !sink->engine->LoadDictionaryLayer(azookey::learning::LayerId::Neologd, result.path)) {
        result.status = azookey::host::NeologdPackStatus::Failed;
        result.error = "pack load failed";
      }
      if (result.status == azookey::host::NeologdPackStatus::Offline) {
        sink->layer->Set(azookey::ipc::kNeologdLayerNotRequested);
        layer_reported = true;
        sink->log->Log(azookey::logging::RuntimeLogLevel::Info, "neologd_pack_load",
                       {{"result", SafeLogText("offline")}});
      } else if (result.status == azookey::host::NeologdPackStatus::Failed) {
        sink->layer->Set(azookey::ipc::kNeologdLayerError, result.error);
        layer_reported = true;
        sink->log->Log(azookey::logging::RuntimeLogLevel::Warn, "neologd_pack_load",
                       {{"result", SafeLogText("error")},
                        {"error_code", SafeLogText("business")},
                        {"reason", SafeLogText(result.error)}});
      } else {
        sink->layer->Set(result.status == azookey::host::NeologdPackStatus::Ready
                             ? azookey::ipc::kNeologdLayerReady
                             : azookey::ipc::kNeologdLayerMissingPack);
        layer_reported = true;
        sink->log->Log(
            azookey::logging::RuntimeLogLevel::Info, "neologd_pack_load",
            {{"result", SafeLogText(result.status == azookey::host::NeologdPackStatus::Ready
                                        ? "ok"
                                        : "missing_pack")}});
      }
    } catch (...) {
      // Nothing escapes a detached thread; the layer stays as the store left it.
      // A throw from the load itself leaves the state unreported, so report it
      // as a load failure; a throw from the log keeps the state already set.
      if (!layer_reported) {
        sink->layer->Set(azookey::ipc::kNeologdLayerError, std::string("pack load failed"));
      }
    }
  }).detach();
}

constexpr const char* kHostVersion = "0.1.0";
constexpr std::int32_t kUnspecifiedFailureHresult = static_cast<std::int32_t>(0x80004005U);
volatile std::sig_atomic_t g_signal_stop_requested = 0;

std::string CreateHostGenerationId() {
  std::array<unsigned char, 16> bytes{};
  std::random_device random;
  for (auto& byte : bytes) {
    byte = static_cast<unsigned char>(random());
  }
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0fU) | 0x40U);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3fU) | 0x80U);

  char buffer[37]{};
  const auto as_uint = [](unsigned char value) { return static_cast<unsigned int>(value); };
  const int written =
      std::snprintf(buffer, sizeof(buffer),
                    "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                    as_uint(bytes[0]), as_uint(bytes[1]), as_uint(bytes[2]), as_uint(bytes[3]),
                    as_uint(bytes[4]), as_uint(bytes[5]), as_uint(bytes[6]), as_uint(bytes[7]),
                    as_uint(bytes[8]), as_uint(bytes[9]), as_uint(bytes[10]), as_uint(bytes[11]),
                    as_uint(bytes[12]), as_uint(bytes[13]), as_uint(bytes[14]), as_uint(bytes[15]));
  return written == 36 ? std::string(buffer, 36) : std::string();
}

void HandleSignal(int) { g_signal_stop_requested = 1; }

#ifdef _WIN32
std::atomic<bool> g_console_stop_requested{false};
HANDLE g_main_thread = nullptr;
HANDLE g_shutdown_complete = nullptr;
// Guards g_stdio_io_in_progress so a cancellation cannot land after main has
// left stdio I/O and started other I/O, such as the shutdown flush.
SRWLOCK g_stdio_io_lock = SRWLOCK_INIT;
bool g_stdio_io_in_progress = false;

BOOL WINAPI HandleConsoleControl(DWORD control_type) {
  switch (control_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
      g_console_stop_requested.store(true, std::memory_order_relaxed);
      // StopRequested() may have just been checked before stdio enters a
      // blocking read or write. Retry cancellation while main unwinds to close that
      // race without performing persistence work in the control handler.
      // Cancel only while main is in stdio I/O: CancelSynchronousIo also
      // aborts the learning flush's file I/O with ERROR_OPERATION_ABORTED.
      for (DWORD waited_ms = 0; waited_ms < 4500; waited_ms += 10) {
        AcquireSRWLockExclusive(&g_stdio_io_lock);
        if (g_stdio_io_in_progress && g_main_thread != nullptr) {
          CancelSynchronousIo(g_main_thread);
        }
        ReleaseSRWLockExclusive(&g_stdio_io_lock);
        if (g_shutdown_complete != nullptr &&
            WaitForSingleObject(g_shutdown_complete, 10) == WAIT_OBJECT_0) {
          break;
        }
      }
      return TRUE;
    default:
      return FALSE;
  }
}

class ConsoleControlRegistration {
 public:
  ConsoleControlRegistration() = default;
  ConsoleControlRegistration(const ConsoleControlRegistration&) = delete;
  ConsoleControlRegistration& operator=(const ConsoleControlRegistration&) = delete;

  bool Register() {
    g_shutdown_complete = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_shutdown_complete == nullptr) return false;

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                         &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      return false;
    }
    registered_ = SetConsoleCtrlHandler(HandleConsoleControl, TRUE) != FALSE;
    return registered_;
  }

  ~ConsoleControlRegistration() {
    if (g_shutdown_complete != nullptr) {
      SetEvent(g_shutdown_complete);
    }
    if (registered_) {
      SetConsoleCtrlHandler(HandleConsoleControl, FALSE);
    }
    // These process-lifetime handles intentionally remain valid until all
    // concurrently running console control handlers have returned.
  }

 private:
  bool registered_ = false;
};
#endif

bool StopRequested() {
  if (g_signal_stop_requested != 0) return true;
#ifdef _WIN32
  return g_console_stop_requested.load(std::memory_order_relaxed);
#else
  return false;
#endif
}

// Reads one stdio request line unless a stop was requested. On Windows the
// console control handler may cancel this read and the response write.
bool ReadStdioLine(std::string& line) {
#ifdef _WIN32
  AcquireSRWLockExclusive(&g_stdio_io_lock);
  if (StopRequested()) {
    ReleaseSRWLockExclusive(&g_stdio_io_lock);
    return false;
  }
  g_stdio_io_in_progress = true;
  ReleaseSRWLockExclusive(&g_stdio_io_lock);
  const bool read = static_cast<bool>(std::getline(std::cin, line));
  AcquireSRWLockExclusive(&g_stdio_io_lock);
  g_stdio_io_in_progress = false;
  ReleaseSRWLockExclusive(&g_stdio_io_lock);
  return read;
#else
  return !StopRequested() && static_cast<bool>(std::getline(std::cin, line));
#endif
}

// Keep stdout insertion and flush inside the same cancellation gate as stdin.
// The gate must be closed before the engine's shutdown flush starts file I/O.
bool WriteStdioResponse(const std::string& response) {
#ifdef _WIN32
  AcquireSRWLockExclusive(&g_stdio_io_lock);
  if (StopRequested()) {
    ReleaseSRWLockExclusive(&g_stdio_io_lock);
    return false;
  }
  g_stdio_io_in_progress = true;
  ReleaseSRWLockExclusive(&g_stdio_io_lock);
#else
  if (StopRequested()) return false;
#endif
  std::cout << response << std::endl;
#ifdef _WIN32
  AcquireSRWLockExclusive(&g_stdio_io_lock);
  g_stdio_io_in_progress = false;
  ReleaseSRWLockExclusive(&g_stdio_io_lock);
#endif
  return static_cast<bool>(std::cout);
}

bool RegisterSignalHandlers() {
#ifdef _WIN32
  return std::signal(SIGINT, HandleSignal) != SIG_ERR &&
         std::signal(SIGTERM, HandleSignal) != SIG_ERR;
#else
  struct sigaction action {};
  action.sa_handler = HandleSignal;
  sigemptyset(&action.sa_mask);
  // Deliberately omit SA_RESTART so a blocked stdio read returns on shutdown.
  action.sa_flags = 0;
  return sigaction(SIGINT, &action, nullptr) == 0 && sigaction(SIGTERM, &action, nullptr) == 0;
#endif
}

void ApplyDefaultBackend(azookey::host::EngineConfig& config) {
  const std::string backend = AZOOKEY_BACKEND_DEFAULT;
  if (backend == "cuda") {
    config.backend = azookey::host::BackendKind::Cuda;
  } else if (backend == "vulkan") {
    config.backend = azookey::host::BackendKind::Vulkan;
  } else {
    config.backend = azookey::host::BackendKind::Cpu;
  }
}

struct HostBackendSelection {
  azookey::host::BackendSystemFacts facts;
  azookey::host::BackendSelection selection;
};

HostBackendSelection SelectAutoBackendForHost(const azookey::host::RuntimeSettings& settings,
                                              bool safe_mode,
                                              azookey::host::PowerSource power_source) {
  HostBackendSelection result;
  azookey::host::BackendSelectionPolicy policy;
  policy.safe_mode = safe_mode;
  // A crash-loop recovery must not walk the adapter and driver paths again.
  if (safe_mode) {
    result.selection = azookey::host::SelectAutoBackend(
        result.facts, azookey::host::CompiledBackendsForThisBuild(), policy);
    return result;
  }
  const auto adapters = azookey::host::MakeSystemAdapterEnumerator();
  const auto libraries = azookey::host::MakeSystemRuntimeLibraryProbe();
  const auto os = azookey::host::MakeSystemOsVersionProbe();
  const bool on_battery =
      azookey::host::OnBatteryForBackendSelection(power_source, settings.power_profile);
  result.facts = azookey::host::CollectBackendSystemFacts(*adapters, *libraries, *os, on_battery);
  result.selection = azookey::host::SelectAutoBackend(
      result.facts, azookey::host::CompiledBackendsForThisBuild(), policy);
  return result;
}

std::string_view BackendRequestSource(bool explicit_backend,
                                      const azookey::host::RuntimeSettings& settings) {
  if (explicit_backend) return "cli";
  if (settings.model.backend_preference != "auto" || settings.backend_preference != "auto") {
    return "settings";
  }
  return "auto";
}

// The adapter names are left out; counts and reason codes are enough to
// tell which branch ran.
void LogBackendSelection(azookey::logging::RuntimeLogger& logger, std::string_view source,
                         azookey::host::BackendKind requested,
                         const HostBackendSelection& backend) {
  const auto& selection = backend.selection;
  const auto& facts = backend.facts;
  logger.Log(azookey::logging::RuntimeLogLevel::Info, "backend_selected",
             {{"source", SafeLogText(std::string(source))},
              {"requested", SafeLogText(azookey::host::BackendName(requested))},
              {"auto_backend", SafeLogText(azookey::host::BackendName(selection.backend))},
              {"reason", SafeLogText(azookey::host::BackendSelectionReasonName(selection.reason))},
              {"adapters_known", facts.adapters.has_value()},
              {"hw_gpu_count", static_cast<uint64_t>(selection.hardware_gpu_count)},
              {"hw_ml_only_count", static_cast<uint64_t>(selection.hardware_ml_only_count)},
              {"vulkan_loader", facts.vulkan_loader_present},
              {"cuda_runtime", facts.cuda_runtime_present},
              {"os_build", static_cast<uint64_t>(facts.os_build.value_or(0))},
              {"winml_os_eligible", selection.winml_os_eligible},
              {"on_battery", facts.on_battery}});
}

// How long a power source must stand before `auto` is resolved again. Docking
// flips the source several times in a second; each backend switch reloads the model.
constexpr std::chrono::seconds kPowerSettleQuiet{5};

#ifdef _WIN32
std::filesystem::path GetExeDirectory() {
  wchar_t buf[MAX_PATH]{};
  GetModuleFileNameW(nullptr, buf, MAX_PATH);
  return std::filesystem::path(buf).parent_path();
}
#endif

void MigrateLegacyDefaultFileIfNeeded(const char* legacy_name,
                                      const std::filesystem::path& target) {
#ifdef _WIN32
  // Use the exe directory rather than CWD so the lookup is deterministic and
  // limited to installer-controlled paths.
  const std::filesystem::path legacy = GetExeDirectory() / legacy_name;
#else
  const std::filesystem::path legacy(legacy_name);
#endif
  if (std::filesystem::exists(target) ||
      std::filesystem::exists(azookey::learning::EncryptedPathFor(target)) ||
      !std::filesystem::exists(legacy)) {
    return;
  }

  std::error_code ec;
  if (!target.parent_path().empty()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) return;
  }
  std::filesystem::copy_file(legacy, target, std::filesystem::copy_options::none, ec);
  if (!ec) {
    std::cerr << "info: migrated legacy user data file " << legacy << " -> " << target << std::endl;
  }
}

bool EnsureFileParentDirectory(const std::filesystem::path& file_path) {
  const auto parent = file_path.parent_path();
  if (parent.empty()) {
    return true;
  }
  std::error_code ec;
  std::filesystem::create_directories(parent, ec);
  return !ec;
}

std::string GetEnvString(const char* name) {
#if defined(_MSC_VER)
  char* value = nullptr;
  size_t length = 0;
  if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) {
    return {};
  }
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
#endif
}

}  // namespace

#ifdef _WIN32
// Windows uses the wide entry point: narrow `main` argv is encoded in the
// process active code page, so a non-ASCII --query or path would already be
// damaged before any parsing. docs/windows-tsf-host-architecture.md defines the
// resulting UTF-8 contract for CLI strings and paths.
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  EtwRegistration etw_registration;
#ifdef _WIN32
  // Construct before the engine so its destructor signals completion only
  // after the engine destructor has flushed pending learning observations.
  ConsoleControlRegistration console_control;
  // Keep diagnostics cancellable on their own thread, including diagnostics
  // from the engine's periodic worker and shutdown save retries.
  azookey::host::StderrPipeWriter stderr_pipe_writer;
#endif
  azookey::host::EngineConfig config;
#ifdef AZOOKEY_HOST_PROCESS_TEST_FLUSH_INTERVAL_SEC
  // Only the shutdown-test executable extends the periodic flush deadline.
  config.learning_flush_interval_sec = AZOOKEY_HOST_PROCESS_TEST_FLUSH_INTERVAL_SEC;
#endif
  ApplyDefaultBackend(config);
  std::string args_error;
  auto command_line = azookey::core::Utf8CommandLineArguments(argc, argv, &args_error);
  if (!command_line) {
    std::cerr << "error: " << args_error << std::endl;
    return 2;
  }
  // argv[0] is the program name, which no option parser consumes.
  std::vector<std::string> raw_args;
  if (!command_line->empty()) {
    raw_args.assign(command_line->begin() + 1, command_line->end());
  }
  if (raw_args.size() == 2 && raw_args[0] == "--model-benchmark-worker") {
    return azookey::host::RunModelBenchmarkWorker(raw_args[1]);
  }
  if (raw_args == std::vector<std::string>{"--probe-vulkan"}) {
    const auto count = azookey::host::ProbeVulkanDevices();
    std::cout << "vulkan_devices=" << count << std::endl;
    return count > 0 ? 0 : 1;
  }
  auto parsed_args = azookey::host::ParseHostArgs(raw_args, std::move(config),
                                                  GetEnvString("AZOOKEY_IPC_HANDSHAKE_TOKEN"));
  if (!parsed_args) {
    std::cerr << "error: " << *parsed_args.error << std::endl;
    return 2;
  }
  azookey::host::SupervisorLifetime supervisor_process(parsed_args.args.supervisor_pid);
  if (!supervisor_process.IsRunning()) {
    std::cerr << "event=supervisor_unavailable win32_error=" << supervisor_process.ErrorCode()
              << std::endl;
    return 3;
  }
  config = std::move(parsed_args.args.config);
  auto explicit_learning_path = std::move(parsed_args.args.explicit_learning_path);
  auto explicit_data_root = std::move(parsed_args.args.explicit_data_root);
  auto explicit_user_dict_path = std::move(parsed_args.args.explicit_user_dict_path);
  auto mock_dict_path = std::move(parsed_args.args.mock_dict_path);
  const bool explicit_backend = parsed_args.args.explicit_backend;
  const bool explicit_model_path = parsed_args.args.explicit_model_path;
  const bool pipe_mode = parsed_args.args.pipe_mode;
  auto pipe_name = std::move(parsed_args.args.pipe_name);
  auto handshake_token = std::move(parsed_args.args.handshake_token);
  auto userdict_args = std::move(parsed_args.args.userdict_args);
  auto lookup_args = std::move(parsed_args.args.lookup_args);
  auto newwords_args = std::move(parsed_args.args.newwords_args);
  auto models_args = std::move(parsed_args.args.models_args);
  const auto resolve_client_token = [&]() {
    if (!handshake_token.empty()) return true;
    const auto token = azookey::ipc::ReadClientHandshakeToken();
    if (!token) return false;
    handshake_token = *token;
    return true;
  };

  azookey::host::UserDataPathInputs path_inputs;
  path_inputs.local_app_data = azookey::host::GetPlatformLocalAppData();
  path_inputs.explicit_root_dir = explicit_data_root;
  path_inputs.explicit_learning_path = explicit_learning_path;
  path_inputs.explicit_user_dict_path = explicit_user_dict_path;
  auto user_paths = azookey::host::ResolveUserDataPaths(path_inputs);
  if (!user_paths) {
    std::cerr << "error: failed to resolve azooKey user data directory" << std::endl;
    return 2;
  }

  if (lookup_args) {
    std::string parse_error;
    auto cli_options = azookey::host::ParseLookupCliArgs(*lookup_args, &parse_error);
    if (!cli_options) {
      std::cerr << "error: " << parse_error << std::endl;
      return 2;
    }
    azookey::host::LookupCliRunOptions run_options;
    run_options.learning_path = user_paths->learning_path;
    run_options.user_dict_path = user_paths->user_dict_path;
    auto result = azookey::host::RunLookupCli(*cli_options, run_options);
    for (const auto& line : result.output_lines) {
      std::cout << line << std::endl;
    }
    if (!result.error.empty()) {
      std::cerr << "error: " << result.error << std::endl;
    }
    return result.exit_code;
  }

  if (models_args) {
    std::string parse_error;
    auto cli_options = azookey::host::ParseModelsCliArgs(*models_args, &parse_error);
    if (!cli_options) {
      std::cerr << "error: " << parse_error << std::endl;
      return 2;
    }
    azookey::host::ModelsCliRunOptions run_options;
    run_options.models_dir = user_paths->models_dir;
    run_options.settings_path = user_paths->settings_path;
    auto result = azookey::host::RunModelsCli(*cli_options, run_options);
    for (const auto& line : result.output_lines) {
      std::cout << line << std::endl;
    }
    if (!result.error.empty()) {
      std::cerr << "error: " << result.error << std::endl;
    }
    return result.exit_code;
  }

  if (newwords_args) {
    std::string parse_error;
    auto cli_options = azookey::host::ParseNewWordsCliArgs(*newwords_args, &parse_error);
    if (!cli_options) {
      std::cerr << "error: " << parse_error << std::endl;
      return 2;
    }
    if (cli_options->command != azookey::host::NewWordsCliCommand::List && !cli_options->offline &&
        !resolve_client_token()) {
      std::cerr << "error: IPC handshake token unavailable" << std::endl;
      return 2;
    }
    azookey::host::NewWordsCliRunOptions run_options;
    run_options.auto_word_store_path = user_paths->auto_word_store_path;
    run_options.pipe_name = pipe_name.empty() ? azookey::ipc::DefaultPipeName() : pipe_name;
    run_options.handshake_token = handshake_token;
    auto result = azookey::host::RunNewWordsCli(*cli_options, run_options);
    for (const auto& line : result.output_lines) {
      std::cout << line << std::endl;
    }
    if (!result.error.empty()) {
      std::cerr << "error: " << result.error << std::endl;
    }
    return result.exit_code;
  }

  if (userdict_args) {
    if (!EnsureFileParentDirectory(user_paths->user_dict_path)) {
      std::cerr << "error: failed to create user dictionary directory: "
                << user_paths->user_dict_path.parent_path() << std::endl;
      return 2;
    }
    if (!explicit_user_dict_path) {
      MigrateLegacyDefaultFileIfNeeded("azookey_user_dict.json", user_paths->user_dict_path);
    }

    std::string parse_error;
    auto cli_options = azookey::host::ParseUserDictCliArgs(*userdict_args, &parse_error);
    if (!cli_options) {
      std::cerr << "error: " << parse_error << std::endl;
      return 2;
    }
    if (!cli_options->offline && !cli_options->dry_run &&
        (cli_options->command == azookey::host::UserDictCliCommand::Add ||
         cli_options->command == azookey::host::UserDictCliCommand::Remove) &&
        !resolve_client_token()) {
      std::cerr << "error: IPC handshake token unavailable" << std::endl;
      return 2;
    }
    azookey::host::UserDictCliRunOptions run_options;
    run_options.user_dict_path = user_paths->user_dict_path;
    run_options.pipe_name = pipe_name.empty() ? azookey::ipc::DefaultPipeName() : pipe_name;
    run_options.handshake_token = handshake_token;
    auto result = azookey::host::RunUserDictCli(*cli_options, run_options);
    for (const auto& line : result.output_lines) {
      std::cout << line << std::endl;
    }
    if (!result.error.empty()) {
      std::cerr << "error: " << result.error << std::endl;
    }
    return result.exit_code;
  }

  azookey::logging::RuntimeLogger runtime_log(
      azookey::logging::RuntimeLoggerOptionsFromEnvironment("host", user_paths->logs_dir));
  if (!azookey::host::EnsureUserDataDirectories(*user_paths)) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Error, "user_data_directory_create_failed",
                    {{"error_code", SafeLogText("business")}});
    azookey::core::EtwLogger::LogError(azookey::core::EtwModule::Host,
                                       azookey::core::EtwErrorCode::Business,
                                       kUnspecifiedFailureHresult);
    std::cerr << "error: failed to create azooKey user data directories under "
              << user_paths->root_dir << std::endl;
    return 2;
  }

  if (!explicit_learning_path) {
    MigrateLegacyDefaultFileIfNeeded("azookey_learning.tsv", user_paths->learning_path);
  }
  if (!explicit_user_dict_path) {
    MigrateLegacyDefaultFileIfNeeded("azookey_user_dict.json", user_paths->user_dict_path);
  }

  azookey::host::SettingsStore settings_store(user_paths->settings_path);
  auto settings_result = settings_store.Load();

  // M47 section 8.5.3: only the resident pipe Host counts crashes. A Host
  // started while the one that wrote the marker is still alive is a duplicate
  // about to fail to listen, not a crash, so it leaves the history alone.
  const auto run_history_path = user_paths->data_dir / "host_run_state.txt";
  constexpr auto kRunHistoryLockTimeout = std::chrono::milliseconds(2000);
  bool owns_run_history = false;
  bool entered_safe_mode = false;
  // Two Hosts starting together must not both read a dead mark and both claim it.
  auto run_history_lock = pipe_mode ? azookey::learning::AcquireExclusiveFileLockForPath(
                                          run_history_path, kRunHistoryLockTimeout)
                                    : std::nullopt;
  if (pipe_mode && !run_history_lock) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "host_run_history_write_failed",
                    {{"error_code", SafeLogText("business")}});
  }
  if (run_history_lock) {
    const auto previous = azookey::host::ReadHostRunHistory(run_history_path)
                              .value_or(azookey::host::HostRunHistory{});
    if (!azookey::host::IsMarkOwnerAlive(previous)) {
      const auto now_epoch_ms =
          static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
      const auto outcome =
          azookey::host::RecordHostStart(previous, azookey::host::CurrentProcessId(),
                                         azookey::host::CurrentProcessStartTime(), now_epoch_ms);
      owns_run_history = azookey::host::WriteHostRunHistory(run_history_path, outcome.next);
      if (!owns_run_history) {
        runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "host_run_history_write_failed",
                        {{"error_code", SafeLogText("business")}});
      }
      if (outcome.previous_run_crashed) {
        runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "host_previous_run_crashed",
                        {{"recent_crashes", static_cast<uint64_t>(outcome.recent_crashes)}});
      }
      if (outcome.crash_loop && !settings_result.settings.safe_mode.enabled) {
        // An unparsable file was already quarantined by the load above, so it
        // now reads as missing; writing a fresh one here would replace settings
        // the user may still recover, which section 8.5.3 rules out.
        const auto entered_at = azookey::host::FormatRfc3339Utc(now_epoch_ms);
        const auto crash_count = static_cast<int32_t>(outcome.recent_crashes);
        entered_safe_mode = settings_result.status != azookey::host::SettingsLoadStatus::Invalid &&
                            settings_store.PersistSafeModeEntered(entered_at, crash_count);
        if (entered_safe_mode) {
          runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "safe_mode_entered",
                          {{"result", SafeLogText("ok")},
                           {"crash_count", static_cast<uint64_t>(outcome.recent_crashes)}});
        } else {
          runtime_log.Log(azookey::logging::RuntimeLogLevel::Error, "safe_mode_entered",
                          {{"result", SafeLogText("error")},
                           {"error_code", SafeLogText("business")},
                           {"crash_count", static_cast<uint64_t>(outcome.recent_crashes)}});
        }
        if (entered_safe_mode) settings_result = settings_store.Load();
        // A writer outside the file lock may have replaced the file in between,
        // and the first UpdateConfig would take the missing flag for the user's
        // clear. The flag is written once more (section 8.5.3, DEV-2165).
        if (entered_safe_mode &&
            azookey::host::SafeModeFlagLostAfterEntry(settings_result, entered_at)) {
          const bool rewritten = settings_store.PersistSafeModeEntered(entered_at, crash_count);
          if (rewritten) {
            runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "safe_mode_flag_rewritten",
                            {{"result", SafeLogText("ok")}});
            settings_result = settings_store.Load();
          } else {
            runtime_log.Log(
                azookey::logging::RuntimeLogLevel::Error, "safe_mode_flag_rewritten",
                {{"result", SafeLogText("error")}, {"error_code", SafeLogText("business")}});
          }
        }
      }
    }
    run_history_lock.reset();
  }
  // Entering counts even if a save raced the reload and dropped the flag again.
  const bool safe_mode = entered_safe_mode || settings_result.settings.safe_mode.enabled;
  // Section 8.5.3: the engine config below must carry the SafeMode values (no
  // typo correction, no mining, ...) even when that reload lost the flag, as
  // the engine enters SafeMode either way (DEV-2091).
  settings_result.settings =
      azookey::host::SettingsForEngineConfig(std::move(settings_result.settings), safe_mode);
  const auto mark_clean_exit = [&]() {
    if (!owns_run_history) return;
    // Clear only this process's own mark: a Host that lost the pipe to another
    // one must not erase the mark of the Host that is running.
    auto lock = azookey::learning::AcquireExclusiveFileLockForPath(run_history_path,
                                                                   kRunHistoryLockTimeout);
    const auto current = lock ? azookey::host::ReadHostRunHistory(run_history_path) : std::nullopt;
    if (!current || !azookey::host::IsOwnMark(*current)) return;
    if (!azookey::host::WriteHostRunHistory(run_history_path,
                                            azookey::host::RecordHostCleanExit())) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "host_run_history_write_failed",
                      {{"error_code", SafeLogText("business")}});
    }
  };
  CrashRegistration crash_registration;
  azookey::core::CrashReporting::Initialize(azookey::core::CrashModule::Host,
                                            settings_result.settings.crash_report_consent == "local"
                                                ? azookey::core::CrashConsent::Local
                                                : azookey::core::CrashConsent::Off);
  runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "crash_reporting_status",
                  {{"status", static_cast<uint64_t>(azookey::core::CrashReporting::Status())}});
  const auto cli_backend = config.backend;
  const auto cli_model_path = config.model_path;
  // M24: settings `auto` resolves to what BackendSelector picks for this
  // machine; an explicit --backend and a non-auto preference still win.
  // M25: read once, so the backend and the settings start from the same power
  // source, and a change before the watcher starts can be caught up with.
  const auto startup_power_source = azookey::host::QuerySystemPowerSource();
  const auto auto_backend =
      SelectAutoBackendForHost(settings_result.settings, safe_mode, startup_power_source);
  const auto default_backend = auto_backend.selection.backend;
  config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      config, settings_result.settings, default_backend, [startup_power_source] {
        auto environment = azookey::host::QueryInferenceThreadEnvironment();
        environment.power_source = startup_power_source;
        return environment;
      });
  if (explicit_backend) {
    config.backend = cli_backend;
  }
  LogBackendSelection(runtime_log, BackendRequestSource(explicit_backend, settings_result.settings),
                      config.backend, auto_backend);
  // SafeMode runs no model, including one named on the command line.
  if (explicit_model_path && !safe_mode) {
    config.model_path = cli_model_path;
  }
  if (settings_result.settings.backend_preference_conflict) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "backend_preference_conflict",
                    {{"result", SafeLogText("ok")}, {"error_code", SafeLogText("business")}});
  }
  if (settings_result.status == azookey::host::SettingsLoadStatus::Invalid) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "settings_load_failed",
                    {{"result", SafeLogText("error")}, {"error_code", SafeLogText("business")}});
    std::cerr << "warn: invalid settings.json";
    if (settings_result.error) std::cerr << ": " << *settings_result.error;
    if (settings_result.quarantined_path) {
      std::cerr << " (quarantined at " << *settings_result.quarantined_path << ")";
    }
    std::cerr << std::endl;
  }

  // Shared by the loads of the five stores, so held files delay the start once
  // (learning-data-management-spec section 11.1). Only the typo load that waits
  // for the pipe has its own.
  azookey::learning::TransientReadRetry load_retry;
  azookey::learning::LearningStore store(user_paths->learning_path);
  const bool learning_loaded = store.Load(&load_retry);
  LogLearningLoad(runtime_log, "learning_load", store, learning_loaded);

  azookey::learning::UserDictionary user_dict(user_paths->user_dict_path);
  const bool user_dict_loaded = user_dict.Load(&load_retry);
  LogBusinessOutcome(runtime_log,
                     user_dict_loaded ? azookey::logging::RuntimeLogLevel::Info
                                      : azookey::logging::RuntimeLogLevel::Warn,
                     "user_dictionary_load", user_dict_loaded ? "ok" : "error");

  // M55 v2 store (typo-correction-learning-spec section 12.8): the load
  // migrates the v1 store or rebuilds a corrupt file as it goes. Another Host
  // may be running until this one has the pipe, and may save the v2 file
  // meanwhile, so a pipe Host does neither before that (DEV-2958).
  azookey::learning::TypoLearningStore typo_store(user_paths->typo_store_path);
  const auto load_typo_store = [&typo_store](azookey::learning::TransientReadRetry& retry) {
    return typo_store.Load(
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count()),
        &retry);
  };
  // The log carries the outcome and counts only, never a reading.
  const auto log_typo_load = [&runtime_log](
                                 const azookey::learning::TypoLearningLoadResult& typo_load) {
    using azookey::learning::TypoLearningLoadIssue;
    using azookey::learning::TypoLearningMode;
    const char* mode = typo_load.mode == TypoLearningMode::V2           ? "v2"
                       : typo_load.mode == TypoLearningMode::V1Fallback ? "v1_fallback"
                                                                        : "blocked";
    const char* issue = "none";
    switch (typo_load.issue) {
      case TypoLearningLoadIssue::None:
        break;
      case TypoLearningLoadIssue::SqliteUnavailable:
        issue = "sqlite_unavailable";
        break;
      case TypoLearningLoadIssue::V2Unreadable:
        issue = "v2_unreadable";
        break;
      case TypoLearningLoadIssue::V2TooNew:
        issue = "v2_too_new";
        break;
      case TypoLearningLoadIssue::V1StoreUnreadable:
        issue = "v1_store_unreadable";
        break;
      case TypoLearningLoadIssue::V1BackupUnreadable:
        issue = "v1_backup_unreadable";
        break;
      case TypoLearningLoadIssue::MigrationFailed:
        issue = "migration_failed";
        break;
      case TypoLearningLoadIssue::CorruptCopyFailed:
        issue = "corrupt_copy_failed";
        break;
    }
    const bool degraded = typo_load.mode != TypoLearningMode::V2 ||
                          typo_load.issue != TypoLearningLoadIssue::None ||
                          typo_load.rebuilt_from_corruption;
    if (typo_load.mode == TypoLearningMode::Blocked) {
      // A store that stops saving is a dictionary I/O failure (observability-spec
      // section 7.4), so the error carries its category.
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "typo_store_load",
                      {{"result", SafeLogText("error")},
                       {"error_code", SafeLogText("business")},
                       {"mode", SafeLogText(mode)},
                       {"issue", SafeLogText(issue)},
                       {"rebuilt", typo_load.rebuilt_from_corruption},
                       {"corruption_reason", SafeLogText(typo_load.corruption_reason)},
                       {"migrated_pairs", static_cast<uint64_t>(typo_load.migrated_pairs)},
                       {"v1_store_pending", typo_load.v1_store_pending}});
    } else {
      runtime_log.Log(degraded ? azookey::logging::RuntimeLogLevel::Warn
                               : azookey::logging::RuntimeLogLevel::Info,
                      "typo_store_load",
                      {{"result", SafeLogText("ok")},
                       {"mode", SafeLogText(mode)},
                       {"issue", SafeLogText(issue)},
                       {"rebuilt", typo_load.rebuilt_from_corruption},
                       {"corruption_reason", SafeLogText(typo_load.corruption_reason)},
                       {"migrated_pairs", static_cast<uint64_t>(typo_load.migrated_pairs)},
                       {"v1_store_pending", typo_load.v1_store_pending}});
    }
  };
  // Empty until the load that waits for the pipe.
  auto typo_load = pipe_mode ? typo_store.LoadWithoutWriting(&load_retry)
                             : std::optional(load_typo_store(load_retry));
  if (typo_load) log_typo_load(*typo_load);

  azookey::learning::AutoWordStore auto_word_store(user_paths->auto_word_store_path);
  const bool auto_word_store_loaded = auto_word_store.Load(&load_retry);
  LogBusinessOutcome(runtime_log,
                     auto_word_store_loaded ? azookey::logging::RuntimeLogLevel::Info
                                            : azookey::logging::RuntimeLogLevel::Warn,
                     "auto_word_store_load", auto_word_store_loaded ? "ok" : "error");

  // M60: English commits learn here, never in the kana-kanji store above.
  // The store saves to the v2 file beside the M7 path, encrypted (.enc).
  azookey::learning::LearningStore english_store(user_paths->english_learning_path);
  const bool english_store_loaded = english_store.Load(&load_retry);
  LogLearningLoad(runtime_log, "english_learning_load", english_store, english_store_loaded);
  // Spec section 3-3: sweep pending words that were never confirmed, once per
  // start rather than on every observation.
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  const bool auto_words_pruned =
      auto_word_store.PrunePending(now_epoch_sec,
                                   azookey::learning::kAutoWordDefaultPendingMaxAgeSec) > 0;
  // Called once this Host is known to be the one that serves. Another Host may be running until
  // the pipe is taken, and may have saved words since the load above. A stdio Host takes no pipe,
  // so nothing keeps it from running, and saving, beside the Host that serves the pipe.
  const auto save_pruned_auto_words = [&auto_word_store, auto_words_pruned] {
    if (auto_words_pruned) (void)auto_word_store.Save();
  };

  auto converter = std::make_unique<azookey::core::SimpleConverter>();
  if (!mock_dict_path.empty()) {
    converter->LoadFromTsv(mock_dict_path);
  }

  azookey::learning::RerankerTraceStore exposure_trace(
      user_paths->learning_path.parent_path() / "reranker_trace.jsonl.enc",
      [&runtime_log](std::string_view reason) {
        runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "reranker_trace_storage",
                        {{"reason", SafeLogText(std::string(reason))}});
      });
  azookey::host::InferenceEngine engine(std::move(converter), &store, config, &runtime_log);
  // Rows read from an M7 file are unsaved from the start. A Host that ends because another one has
  // the pipe must not write them over what that one has saved since (DEV-2911).
  if (pipe_mode) engine.HoldLearningSaves();
  engine.SetUserDictionary(&user_dict);
  // Section 12.12.2: the published privacy_mode_secure, which is also on
  // for an invalid settings.json (fail closed); HandleUpdateConfig follows
  // every reload.
  bool privacy_secure;
  bool exposure_learning_allowed;
  {
    const auto privacy = settings_store.LockPrivacyPolicy();
    privacy_secure = privacy.privacy_mode_secure;
    exposure_learning_allowed = !privacy.policy.secure && privacy.policy.learning_allowed;
  }
  engine.SetTypoWritesSuspended(privacy_secure);
  engine.SetTinyRerankerPrivacyMode(privacy_secure);
  engine.SetExposureTracePolicy(config.exposure_trace_enabled, exposure_learning_allowed);
  engine.SetRerankerTraceStore(&exposure_trace);
  std::filesystem::path tiny_user_models;
  if (path_inputs.local_app_data) tiny_user_models = *path_inputs.local_app_data / "azooKey/models";
  std::filesystem::path tiny_bundled_models;
#ifdef _WIN32
  if (const auto exe_dir = GetExeDirectory(); !exe_dir.empty())
    tiny_bundled_models = exe_dir / "models";
#endif
  engine.SetTinyRerankerModelDirectories(std::move(tiny_user_models),
                                         std::move(tiny_bundled_models));
  if (typo_load) engine.SetTypoStore(&typo_store);
  engine.SetAutoWordStore(&auto_word_store);
  engine.SetEnglishLearningStore(&english_store);
  // No distribution endpoint is configured until the release asset contract is approved.
  const std::wstring trending_asset_url;
  azookey::host::TrendingFetchDependencies trending_dependencies;
  trending_dependencies.report = [&runtime_log](azookey::host::TrendingFetchStatus status) {
    using azookey::host::TrendingFetchStatus;
    const char* result = "failed";
    switch (status) {
      case TrendingFetchStatus::Disabled:
        result = "disabled";
        break;
      case TrendingFetchStatus::SourceUnavailable:
        result = "source_unavailable";
        break;
      case TrendingFetchStatus::Unchanged:
        result = "unchanged";
        break;
      case TrendingFetchStatus::Ingested:
        result = "ingested";
        break;
      case TrendingFetchStatus::Failed:
        result = "failed";
        break;
      case TrendingFetchStatus::Cancelled:
        result = "cancelled";
        break;
    }
    if (status == TrendingFetchStatus::Failed || status == TrendingFetchStatus::SourceUnavailable) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "trending_word_fetch",
                      {{"result", SafeLogText("error")},
                       {"reason", SafeLogText(result)},
                       {"error_code", SafeLogText("business")}});
    } else {
      runtime_log.Log(
          azookey::logging::RuntimeLogLevel::Info, "trending_word_fetch",
          {{"result", SafeLogText(status == TrendingFetchStatus::Cancelled ? "cancelled" : "ok")},
           {"reason", SafeLogText(result)}});
    }
  };
  trending_dependencies.ingest_and_save =
      [&engine](const std::vector<azookey::learning::AutoWord>& words, uint64_t now_epoch,
                bool auto_promote, const std::function<bool()>& still_current) {
        using Outcome = azookey::host::InferenceEngine::TrendingIngestOutcome;
        using azookey::host::TrendingFetchStatus;
        switch (engine.IngestTrendingWords(words, now_epoch, auto_promote, still_current)) {
          case Outcome::Saved:
            return TrendingFetchStatus::Ingested;
          case Outcome::Cancelled:
            return TrendingFetchStatus::Cancelled;
          case Outcome::SaveFailed:
            break;
        }
        return TrendingFetchStatus::Failed;
      };
  // Declared after the stores and before dispatchers so the worker joins before store teardown.
  azookey::host::TrendingWordFetcher trending_fetcher(
      auto_word_store, auto_word_store.path().parent_path() / "trending-words.json",
      trending_asset_url, std::move(trending_dependencies));
  const auto update_trending_settings =
      [&trending_fetcher](const azookey::host::EngineConfig& applied) {
        trending_fetcher.UpdateSettings(applied.auto_word_trending_enabled,
                                        applied.auto_word_trending_interval_hours,
                                        applied.auto_word_auto_register);
      };
  update_trending_settings(engine.config());
  // M32 update check (sideload-packaging-spec section 6). Opt-in; the config already turns it
  // off under privacy.mode=offline, and a change cancels a check in progress.
  azookey::host::UpdateCheckerOptions update_options;
  update_options.current_version = AZOOKEY_PRODUCT_VERSION_STRING;
  update_options.status_path = user_paths->settings_path.parent_path() / "update-status.json";
  update_options.notification_path =
      user_paths->settings_path.parent_path() / "update-notification.json";
  azookey::host::UpdateCheckDependencies update_dependencies;
  // An invalid reload applies no config, so the checker also asks the published privacy policy:
  // that turns secure (fail closed) for an invalid or unreadable settings.json.
  update_dependencies.network_allowed = [&settings_store] {
    return !settings_store.LockPrivacyPolicy().privacy_mode_secure;
  };
  update_dependencies.report = [&runtime_log](azookey::host::UpdateCheckStatus status) {
    using azookey::host::UpdateCheckStatus;
    const char* result = "failed";
    switch (status) {
      case UpdateCheckStatus::Disabled:
        result = "disabled";
        break;
      case UpdateCheckStatus::UpToDate:
        result = "up_to_date";
        break;
      case UpdateCheckStatus::UpdateAvailable:
        result = "update_available";
        break;
      case UpdateCheckStatus::Failed:
        result = "failed";
        break;
      case UpdateCheckStatus::Cancelled:
        result = "cancelled";
        break;
    }
    if (status == UpdateCheckStatus::Failed) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "update_check",
                      {{"result", SafeLogText("error")},
                       {"reason", SafeLogText(result)},
                       {"error_code", SafeLogText("business")}});
    } else {
      runtime_log.Log(
          azookey::logging::RuntimeLogLevel::Info, "update_check",
          {{"result", SafeLogText(status == UpdateCheckStatus::Cancelled ? "cancelled" : "ok")},
           {"reason", SafeLogText(result)}});
    }
  };
  // One toast per newer version; a click opens the release page the checker already limited to
  // the repository's releases (sideload-packaging-spec section 6.3). Only the pipe Host, the one
  // the user's session runs, notifies: a stdio Host beside it would notify the same version again.
  if (pipe_mode) {
    update_dependencies.notify_update =
        [&runtime_log](const azookey::host::AvailableRelease& release) {
          using azookey::host::UpdateToastResult;
          const auto outcome = azookey::host::ShowUpdateToast(release.version, release.url);
          if (outcome.result == UpdateToastResult::Failed) {
            runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "update_notification",
                            {{"result", SafeLogText("error")},
                             {"reason", SafeLogText("failed")},
                             {"error_code", SafeLogText("business")},
                             {"stage", SafeLogText(outcome.stage)},
                             {"hresult", static_cast<int64_t>(outcome.hresult)}});
          } else {
            runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "update_notification",
                            {{"result", SafeLogText("ok")},
                             {"reason", SafeLogText(outcome.result == UpdateToastResult::Shown
                                                        ? "shown"
                                                        : "disabled_by_system")}});
          }
          return outcome.result == UpdateToastResult::Shown;
        };
  }
  azookey::host::UpdateChecker update_checker(std::move(update_options),
                                              std::move(update_dependencies));
  // DEV-1974 (sideload-packaging-spec section 6.3): the settings app's download of the update
  // the checker found. It runs only while the check may (opt-in, not offline, not secure) and
  // stops when a reload turns that off.
  auto update_fetch_settings = std::make_shared<UpdateFetchSettings>();
  azookey::host::UpdateFetchOptions update_fetch_options;
  update_fetch_options.current_version = AZOOKEY_PRODUCT_VERSION_STRING;
  update_fetch_options.status_path = user_paths->settings_path.parent_path() / "update-status.json";
  update_fetch_options.updates_dir = user_paths->settings_path.parent_path() / "updates";
  azookey::host::UpdateFetchDependencies update_fetch_dependencies;
  update_fetch_dependencies.allowed = [update_fetch_settings, &settings_store] {
    return update_fetch_settings->enabled.load() &&
           !settings_store.LockPrivacyPolicy().privacy_mode_secure;
  };
  update_fetch_dependencies.channel = [update_fetch_settings] {
    std::lock_guard<std::mutex> lock(update_fetch_settings->mutex);
    return update_fetch_settings->channel;
  };
  // DEV-2081: where the Vulkan add-on is installed, its MSI of the same version follows the base.
  update_fetch_dependencies.vulkan_addon_installed = azookey::host::VulkanAddonInstalled;
  const auto update_fetch = std::make_shared<azookey::host::UpdateFetchService>(
      std::move(update_fetch_options), std::move(update_fetch_dependencies), &runtime_log);
  UpdateFetchShutdownGuard update_fetch_guard(update_fetch);
  // DEV-2076 (sideload-packaging-spec section 6.1): the Microsoft Store updates a package it
  // delivered, so under that identity neither the check nor the download runs, whatever
  // autoUpdate.enabled says. Asked once: a process's package identity does not change.
  const bool updates_managed_by_store =
      azookey::host::UpdatesManagedByStore(azookey::host::ProbeCurrentPackage());
  const auto apply_update_check_settings =
      [&update_checker, update_fetch_settings,
       updates_managed_by_store](const azookey::host::EngineConfig& applied) {
        const bool enabled = applied.auto_update_enabled && !updates_managed_by_store;
        update_checker.UpdateSettings(enabled, applied.auto_update_channel,
                                      applied.auto_update_check_interval_hours);
        {
          std::lock_guard<std::mutex> lock(update_fetch_settings->mutex);
          update_fetch_settings->channel = applied.auto_update_channel;
        }
        update_fetch_settings->enabled = enabled;
      };
  apply_update_check_settings(engine.config());
  if (entered_safe_mode) {
    (void)engine.ApplyHealthEvent(azookey::host::HealthEvent::CrashLoopDetected);
  } else if (safe_mode) {
    engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  }
#ifdef _WIN32
  // Discover only installer-controlled static layers, never the current directory.
  const auto dictionary_directory = GetExeDirectory() / "dict";
  for (const auto& result : engine.LoadBundledDictionaryLayers(dictionary_directory)) {
    if (result.loaded) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "static_dictionary_load",
                      {{"layer", SafeLogText(result.name)}, {"result", SafeLogText("ok")}});
    } else {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "static_dictionary_load",
                      {{"layer", SafeLogText(result.name)},
                       {"result", SafeLogText("error")},
                       {"error_code", SafeLogText("business")}});
    }
  }
#endif
  // Declared after engine and runtime_log so it is destroyed before them.
  auto neologd_pack_sink = std::make_shared<NeologdPackSink>();
  neologd_pack_sink->engine = &engine;
  neologd_pack_sink->log = &runtime_log;
  neologd_pack_sink->layer = std::make_shared<azookey::host::NeologdLayerState>();
  neologd_pack_sink->network_allowed = !settings_store.settings().offline_mode;
  NeologdPackSinkGuard neologd_pack_guard(neologd_pack_sink);
  // DEV-1821: the default catalog matches model.selectedPath at each load (the format of the
  // matched entry) and backs the settings app's fetch. The fetch shares the neologd pack's
  // offline switch; the service is shut down here, before the engine and the log go away.
  const auto catalog_matcher =
      azookey::host::MakeDefaultCatalogModelMatcher(user_paths->models_dir);
  const auto catalog_fetch =
      catalog_matcher
          ? std::make_shared<azookey::host::CatalogFetchService>(
                catalog_matcher,
                [] { return std::make_unique<azookey::host::HttpPackDownloader>(); },
                [sink = neologd_pack_sink] { return sink->network_allowed.load(); }, &runtime_log)
          : nullptr;
  CatalogFetchShutdownGuard catalog_fetch_guard(catalog_fetch);
  // Settings reach the pack only at startup (auto-word-registration-spec section 15.14),
  // except that offline mode keeps blocking its network access during the session.
  // Called once this Host owns its transport, so a rejected duplicate never downloads.
  const auto start_neologd_pack = [&] {
    if (config.dictionary.neologd_enabled && !safe_mode && !user_paths->packs_dir.empty()) {
      StartNeologdPackLoad(neologd_pack_sink, user_paths->packs_dir);
    }
  };
  // Started where the neologd pack starts, once this Host owns its transport:
  // a rejected duplicate never contends for the English dictionary's lock.
  EnglishBackfillWorker english_backfill(engine);
  const auto start_english_backfill = [&] {
    if (!safe_mode) english_backfill.Start();
  };
#ifdef AZOOKEY_HOST_PROCESS_TEST_MODEL_LOG_FLOOD
  // Test-only executable: exercise the real preload thread and shutdown join
  // without a model or GPU. All diagnostic bytes use the actual llama route.
  auto preload_entered = std::make_shared<std::promise<void>>();
  auto preload_ready = preload_entered->get_future();
  azookey::host::ModelLoadOptions diagnostic_preload;
  diagnostic_preload.path =
      azookey::core::PathToUtf8(user_paths->models_dir / "stderr-fixture-missing.gguf");
  diagnostic_preload.before_probe_for_tests = [preload_entered] {
    preload_entered->set_value();
    for (int i = 0; i < 4096; ++i) {
      azookey::host::detail::WriteModelDiagnostic("llama fixture: model load diagnostic\n");
    }
  };
  if (!engine.StartModelPreload(std::move(diagnostic_preload))) return 1;
  // Model-load's initial learning flush must precede the test's observations.
  preload_ready.wait();
#endif
  if (explicit_model_path && !safe_mode) {
    const bool model_loaded = engine.LoadModel();
    LogBusinessOutcome(runtime_log,
                       model_loaded ? azookey::logging::RuntimeLogLevel::Info
                                    : azookey::logging::RuntimeLogLevel::Error,
                       "model_load", model_loaded ? "ok" : "error");
    if (!model_loaded) {
      std::cerr << "warn: model load failed: " << engine.last_error().value_or("unknown error")
                << " (falling back to SimpleConverter)" << std::endl;
    }
  } else if (settings_store.settings().model.auto_load_on_host_start) {
    azookey::host::ModelLoadOptions preload{config.model_path, config.backend, config.n_gpu_layers,
                                            config.inference_threads};
    preload.resolve_prompt_format =
        azookey::host::CatalogPromptFormatResolver(catalog_matcher, config.model_path);
    const bool preload_started = engine.StartModelPreload(std::move(preload));
    LogBusinessOutcome(runtime_log,
                       preload_started ? azookey::logging::RuntimeLogLevel::Info
                                       : azookey::logging::RuntimeLogLevel::Warn,
                       "model_preload_start", preload_started ? "ok" : "error");
  }

  azookey::host::RequestScheduler scheduler;
  azookey::host::DispatcherConfig dconf;
  dconf.host_version = kHostVersion;
  dconf.protocol_version = azookey::ipc::kHandshakeProtocolVersion;
  dconf.host_generation_id = CreateHostGenerationId();
  if (dconf.host_generation_id.empty()) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "host_generation_id_generation_failed",
                    {{"error_code", SafeLogText("business")}});
    std::cerr << "warn: failed to generate the inference Host generation ID" << std::endl;
  }
#if AZOOKEY_WITH_LLAMA_CPP
  dconf.runtime_tier = "llama_cpp";
#else
  dconf.runtime_tier = "mock";
#endif
  dconf.default_backend = default_backend;
  // A pipe Host rebuilds later, so its connections set this themselves.
  dconf.typo_store_rebuilt = typo_load && typo_load->rebuilt_from_corruption;
  // Preserve the startup decision separately from the loaded backend and
  // the `auto` value that subsequently follows power changes.
  const auto& startup_selection = auto_backend.selection;
  const auto& startup_facts = auto_backend.facts;
  dconf.backend_selection = azookey::ipc::BackendSelectionDiagnostics{
      std::string(BackendRequestSource(explicit_backend, settings_result.settings)),
      azookey::host::BackendName(startup_selection.backend),
      azookey::host::BackendSelectionReasonName(startup_selection.reason),
      startup_facts.adapters.has_value(),
      static_cast<uint64_t>(startup_selection.hardware_gpu_count),
      static_cast<uint64_t>(startup_selection.hardware_ml_only_count),
      startup_facts.vulkan_loader_present,
      startup_facts.cuda_runtime_present,
      startup_facts.os_build.value_or(0),
      startup_selection.winml_os_eligible,
      startup_facts.on_battery};
  // M25: `auto` follows the power source; UpdateConfig reads the current value.
  std::atomic<azookey::host::BackendKind> current_auto_backend{default_backend};
  dconf.auto_backend = [&current_auto_backend] { return current_auto_backend.load(); };
  dconf.models_dir = user_paths->models_dir;
  // The AI transport logs to this Host's logs directory, which `--data-root` may move (DEV-2178).
  dconf.ai_backend =
      std::make_shared<azookey::host::AiBackend>(azookey::host::AiHttpTransport{}, &runtime_log);
  dconf.on_config_applied = [&update_trending_settings, &apply_update_check_settings](
                                const azookey::host::EngineConfig& applied) {
    update_trending_settings(applied);
    apply_update_check_settings(applied);
  };
  dconf.neologd_layer = neologd_pack_sink->layer;
  dconf.on_network_policy_applied = [sink = neologd_pack_sink](bool network_allowed) {
    sink->network_allowed = network_allowed;
  };
  dconf.catalog_matcher = catalog_matcher;
  dconf.catalog_fetch = catalog_fetch;
  dconf.update_fetch = update_fetch;
  if (explicit_backend) {
    dconf.override_backend = cli_backend;
  }
  if (explicit_model_path) {
    dconf.override_model_path = cli_model_path;
  }
  // A resident Host owns the token path for its entire pipe lifetime. A
  // duplicate Host must not rotate the first Host's token before its own
  // pipe listen attempt is rejected.
  std::optional<azookey::learning::ScopedFileLock> handshake_token_owner;
  if (pipe_mode) {
    if (handshake_token.empty()) {
      const auto token_path = azookey::ipc::DefaultHandshakeTokenPath();
      if (token_path) {
        handshake_token_owner = azookey::learning::AcquireExclusiveFileLockForPath(
            *token_path, std::chrono::milliseconds(0));
        if (!handshake_token_owner) {
          runtime_log.Log(azookey::logging::RuntimeLogLevel::Error,
                          "ipc_handshake_token_owner_unavailable",
                          {{"error_code", SafeLogText("transport")}});
          std::cerr << "error: IPC handshake token owner unavailable" << std::endl;
          mark_clean_exit();
          return 2;
        }
        const auto generated = azookey::ipc::GenerateHandshakeToken();
        if (generated && azookey::ipc::PublishHandshakeToken(*token_path, *generated)) {
          handshake_token = *generated;
        }
      }
    }
    if (handshake_token.empty()) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Error, "ipc_handshake_token_unavailable",
                      {{"error_code", SafeLogText("transport")}});
      std::cerr << "error: IPC handshake token unavailable" << std::endl;
      mark_clean_exit();
      return 2;
    }
    dconf.handshake_token = handshake_token;
  }
  // For stdio mode a single Dispatcher suffices (one connection).
  // For pipe mode a new Dispatcher is created per client connection so that
  // each client's authentication state is isolated.
  azookey::host::Dispatcher stdio_dispatcher(&engine, &scheduler, &user_dict, dconf,
                                             &settings_store, &auto_word_store, &runtime_log);

  // M25 (docs/copilot-pc-backend-spec.md section 6): a power source change
  // re-applies the runtime settings, under the lock UpdateConfig takes, so the
  // lane and the thread count follow it. Both take effect from the next
  // conversion. Once the change has stood for kPowerSettleQuiet, `auto`
  // is resolved again and a different backend reloads the model (section 4.4).
  // The held settings lack the SafeMode values after a startup entry whose
  // reload lost the flag, so both rebuilds go through SettingsForEngineConfig
  // with the engine's state (host-availability-spec section 8.5.3, DEV-2091).
  const auto apply_power_change = [&engine, &settings_store, &runtime_log, &current_auto_backend,
                                   update_config_mutex = dconf.update_config_mutex](
                                      azookey::host::PowerSource from,
                                      azookey::host::PowerSource to) {
    std::lock_guard<std::mutex> lock(*update_config_mutex);
    const auto& settings = settings_store.settings();
    engine.ApplyConfig(azookey::host::ApplyRuntimeSettingsToEngineConfig(
        engine.config(),
        azookey::host::SettingsForEngineConfig(
            settings, engine.health_state() == azookey::host::HealthState::SafeMode),
        current_auto_backend.load()));
    runtime_log.Log(
        azookey::logging::RuntimeLogLevel::Info, "power_source_changed",
        {{"from", SafeLogText(std::string(azookey::host::PowerSourceName(from)))},
         {"to", SafeLogText(std::string(azookey::host::PowerSourceName(to)))},
         {"on_battery", azookey::host::OnBatteryForBackendSelection(to, settings.power_profile)},
         {"power_profile", SafeLogText(settings.power_profile)},
         {"lane", SafeLogText(std::string(azookey::host::InferenceLaneName(
                      azookey::host::ResolveInferenceLane(to, settings.power_profile))))}});
  };
  const auto reselect_backend =
      [&engine, &settings_store, &runtime_log, &current_auto_backend, &auto_backend,
       explicit_backend, explicit_model_path, cli_model_path, catalog_matcher,
       update_config_mutex = dconf.update_config_mutex](azookey::host::PowerSource source) {
        std::lock_guard<std::mutex> lock(*update_config_mutex);
        const auto& settings = settings_store.settings();
        const bool on_battery =
            azookey::host::OnBatteryForBackendSelection(source, settings.power_profile);
        azookey::host::PowerBackendReloadState state;
        state.auto_requested = BackendRequestSource(explicit_backend, settings) == "auto";
        state.safe_mode = settings.safe_mode.enabled ||
                          engine.health_state() == azookey::host::HealthState::SafeMode;
        state.model_active = engine.model_loaded() || engine.model_preload_in_progress();
        const auto plan = azookey::host::PlanAutoBackendForPower(
            auto_backend.facts, on_battery, azookey::host::CompiledBackendsForThisBuild(),
            current_auto_backend.load(), state);
        if (!plan.changed) return;
        // Recorded whatever is requested, so UpdateConfig finds `auto` current.
        current_auto_backend = plan.selection.backend;
        HostBackendSelection logged{auto_backend.facts, plan.selection};
        logged.facts.on_battery = on_battery;
        LogBackendSelection(runtime_log, "power_change", plan.selection.backend, logged);
        if (!plan.reload) return;
        // An `auto` request has no CLI backend and no non-auto preference, so the
        // config's backend is the one just selected.
        auto next = azookey::host::ApplyRuntimeSettingsToEngineConfig(
            engine.config(),
            azookey::host::SettingsForEngineConfig(
                settings, engine.health_state() == azookey::host::HealthState::SafeMode),
            plan.selection.backend);
        if (explicit_model_path) next.model_path = cli_model_path;
        engine.ApplyConfig(next);
        if (next.model_path.empty()) return;
        azookey::host::ModelLoadOptions reload{next.model_path, next.backend, next.n_gpu_layers,
                                               next.inference_threads};
        // A --model path is not model.selectedPath, so it is not matched (as at startup).
        if (!explicit_model_path) {
          reload.resolve_prompt_format =
              azookey::host::CatalogPromptFormatResolver(catalog_matcher, next.model_path);
        }
        const auto loaded = engine.LoadModelWithResult(reload);
        LogBusinessOutcome(runtime_log,
                           loaded.ok ? azookey::logging::RuntimeLogLevel::Info
                                     : azookey::logging::RuntimeLogLevel::Warn,
                           "power_backend_reload", loaded.ok ? "ok" : "error");
      };
  azookey::host::PowerChangeWorker power_change_worker(apply_power_change, reselect_backend,
                                                       kPowerSettleQuiet);
  azookey::host::PowerStateTracker power_tracker(
      azookey::host::QuerySystemPowerSource,
      [&power_change_worker](azookey::host::PowerSource from, azookey::host::PowerSource to) {
        power_change_worker.Request(from, to);
      });
  // The settings applied at startup read the power source earlier, before the
  // dictionaries and the model preload; catch up if it has changed since.
  if (startup_power_source != power_tracker.current()) {
    power_change_worker.Request(startup_power_source, power_tracker.current());
  }
  azookey::host::PowerStatusWatcher power_watcher(power_tracker);
  if (power_watcher.Start()) {
    runtime_log.Log(
        azookey::logging::RuntimeLogLevel::Info, "power_watch_started",
        {{"power_source",
          SafeLogText(std::string(azookey::host::PowerSourceName(power_tracker.current())))}});
    // Resample once the window is up: a change between the tracker's first
    // sample and the window's creation would otherwise go unnoticed.
    (void)power_tracker.OnPowerBroadcast(azookey::host::kPowerBroadcastStatusChange);
  } else {
    // Without the watcher the power source sampled at startup stays in effect.
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "power_watch_unavailable",
                    {{"error_code", SafeLogText("business")}});
  }

  const auto startup_health = engine.health_snapshot();
  std::cerr << "azookey inference-host started. backend="
            << azookey::host::BackendName(startup_health.backend)
            << " learning=" << azookey::core::PathToUtf8(user_paths->learning_path)
            << " user_dict=" << azookey::core::PathToUtf8(user_paths->user_dict_path)
            << " model_loaded=" << (startup_health.model_loaded ? "true" : "false");
  if (startup_health.model_preload_in_progress) {
    std::cerr << " model_preload=preloading";
  }
  std::cerr << std::endl;
  runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "backend_selected",
                  {{"backend", SafeLogText(azookey::host::BackendName(startup_health.backend))}});
  runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "host_started",
                  {{"backend", SafeLogText(azookey::host::BackendName(startup_health.backend))},
                   {"model_loaded", startup_health.model_loaded},
                   {"model_preload_in_progress", startup_health.model_preload_in_progress}});

  if (!RegisterSignalHandlers()) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn,
                    "shutdown_signal_handler_register_failed",
                    {{"error_code", SafeLogText("business")}});
    std::cerr << "warn: failed to register process shutdown signal handlers" << std::endl;
  }
#ifdef _WIN32
  if (!console_control.Register()) {
    runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn,
                    "console_shutdown_handler_register_failed",
                    {{"error_code", SafeLogText("business")}});
    std::cerr << "warn: failed to register Windows console shutdown handler" << std::endl;
  }
#endif

  if (pipe_mode) {
    if (pipe_name.empty()) {
      pipe_name = azookey::ipc::DefaultPipeName();
    }

    // Whoever comes first loads, and the others wait for it. Returns the outcome.
    std::once_flag typo_load_finished;
    const auto finish_typo_load = [&]() -> const azookey::learning::TypoLearningLoadResult& {
      std::call_once(typo_load_finished, [&] {
        if (typo_load) return;
        // Set once the store is in use, so an exception never leaves it unused for good: before
        // that the next caller loads again.
        // The stores read since may have used up load_retry. A backup held for a moment would then
        // be left out of a store made again from corruption for good.
        azookey::learning::TransientReadRetry retry;
        auto loaded = load_typo_store(retry);
        engine.SetTypoStore(&typo_store);
        typo_load = std::move(loaded);
        log_typo_load(*typo_load);
      });
      return *typo_load;
    };
    azookey::ipc::NamedPipeServer server;
    if (!server.Start(pipe_name, [&engine, &scheduler, &user_dict, &settings_store,
                                  &auto_word_store, &runtime_log, &finish_typo_load, dconf]() {
          // A client may connect before Start returns here, and its commits save.
          engine.ReleaseLearningSaves();
          auto connection_config = dconf;
          connection_config.typo_store_rebuilt = finish_typo_load().rebuilt_from_corruption;
          auto d = std::make_shared<azookey::host::Dispatcher>(
              &engine, &scheduler, &user_dict, std::move(connection_config), &settings_store,
              &auto_word_store, &runtime_log);
          return [d](const azookey::ipc::Envelope& env) { return d->Dispatch(env); };
        })) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Error, "pipe_listen_failed",
                      {{"result", SafeLogText("error")}, {"error_code", SafeLogText("transport")}});
      azookey::core::EtwLogger::LogError(azookey::core::EtwModule::Host,
                                         azookey::core::EtwErrorCode::Transport,
                                         kUnspecifiedFailureHresult);
      std::cerr << "error: failed to start named pipe server: " << pipe_name << std::endl;
      mark_clean_exit();
      return 2;
    }

    runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "pipe_listening",
                    {{"result", SafeLogText("ok")}});
    std::cerr << "named pipe listening: " << pipe_name << std::endl;
    engine.ReleaseLearningSaves();
    (void)finish_typo_load();
    save_pruned_auto_words();
    start_neologd_pack();
    start_english_backfill();
    trending_fetcher.Start();
    update_checker.Start();
    auto supervisor_state = supervisor_process.GetState();
    while (!StopRequested() &&
           supervisor_state == azookey::host::SupervisorLifetime::State::Running) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      supervisor_state = supervisor_process.GetState();
    }
    server.Stop();
    trending_fetcher.Stop();
    update_checker.Stop();
    const bool wait_failed = supervisor_state == azookey::host::SupervisorLifetime::State::Failed;
    const auto stop_reason = wait_failed       ? "supervisor_wait_failed"
                             : StopRequested() ? "requested"
                                               : "supervisor_exited";
    if (wait_failed) {
      runtime_log.Log(
          azookey::logging::RuntimeLogLevel::Error, "host_stopped",
          {{"result", SafeLogText("error")},
           {"error_code", SafeLogText("transport")},
           {"stop_reason", SafeLogText(stop_reason)},
           {"win32_error", SafeLogText(std::to_string(supervisor_process.ErrorCode()))}});
    } else {
      runtime_log.Log(
          azookey::logging::RuntimeLogLevel::Info, "host_stopped",
          {{"result", SafeLogText("ok")},
           {"stop_reason", SafeLogText(stop_reason)},
           {"win32_error", SafeLogText(std::to_string(supervisor_process.ErrorCode()))}});
    }
    mark_clean_exit();
    return wait_failed ? 3 : 0;
  }

  save_pruned_auto_words();
  start_neologd_pack();
  start_english_backfill();
  trending_fetcher.Start();
  update_checker.Start();
  std::string line;
  while (ReadStdioLine(line)) {
    if (line.empty()) continue;
    auto env = azookey::ipc::Deserialize(line);
    if (!env) {
      runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "stdio_envelope_parse_failed",
                      {{"result", SafeLogText("error")}, {"error_code", SafeLogText("protocol")}});
      std::cerr << "warn: failed to parse envelope" << std::endl;
      continue;
    }
    auto resp = stdio_dispatcher.Dispatch(*env);
    if (resp) {
      if (auto serialized = azookey::ipc::Serialize(*resp)) {
        if (!WriteStdioResponse(*serialized)) break;
      } else {
        runtime_log.Log(azookey::logging::RuntimeLogLevel::Warn, "stdio_envelope_serialize_failed",
                        {{"request_id", env->request_id},
                         {"result", SafeLogText("error")},
                         {"error_code", SafeLogText("protocol")}});
        std::cerr << "warn: failed to serialize response envelope" << std::endl;
      }
    }
  }
  trending_fetcher.Stop();
  update_checker.Stop();
  runtime_log.Log(azookey::logging::RuntimeLogLevel::Info, "host_stopped",
                  {{"result", SafeLogText("ok")}});
  return 0;
}
