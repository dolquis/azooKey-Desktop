#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winioctl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "azookey/core/Candidate.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/host/UserDictCli.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/FileLock.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/UserDictionary.h"

namespace {

constexpr DWORD kProcessTimeoutMs = 15000;
std::atomic<HANDLE> g_control_received{nullptr};

// Returns the last 8 KiB, where the error that ended the process is logged.
std::string ReadLog(const std::filesystem::path& path) {
  constexpr std::streamoff kTailBytes = 8192;
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  const std::streamoff size = input ? static_cast<std::streamoff>(input.tellg()) : 0;
  input.seekg(std::max<std::streamoff>(0, size - kTailBytes));
  std::string text(static_cast<size_t>(std::min(size, kTailBytes)), '\0');
  input.read(text.data(), static_cast<std::streamsize>(text.size()));
  text.resize(static_cast<size_t>(input.gcount()));
  return text;
}

BOOL WINAPI IgnoreTestConsoleControl(DWORD event) {
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
  if (const HANDLE received = g_control_received.load(std::memory_order_acquire)) {
    SetEvent(received);
  }
  return TRUE;
}

class ChildProcess {
 public:
  ChildProcess() = default;
  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;
  ~ChildProcess() {
    if (process_ != nullptr) {
      if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) {
        TerminateProcess(process_, 1);  // Only a child created by this test.
        WaitForSingleObject(process_, kProcessTimeoutMs);
      }
      CloseHandle(process_);
    }
    if (thread_ != nullptr) CloseHandle(thread_);
  }

  bool Start(const std::filesystem::path& executable, const std::vector<std::wstring>& args,
             DWORD flags, const std::filesystem::path& log_path = {},
             HANDLE stdin_override = nullptr, HANDLE stdout_override = nullptr,
             HANDLE stderr_override = nullptr) {
    std::wstring command = L"\"" + executable.wstring() + L"\"";
    for (const auto& arg : args) command += L" \"" + arg + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    HANDLE log = nullptr;
    HANDLE input = nullptr;
    if (!log_path.empty()) {
      SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
      log = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (log == INVALID_HANDLE_VALUE || input == INVALID_HANDLE_VALUE) {
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
        return false;
      }
      startup.dwFlags |= STARTF_USESTDHANDLES;
      startup.hStdInput = stdin_override != nullptr ? stdin_override : input;
      startup.hStdOutput = stdout_override != nullptr ? stdout_override : log;
      startup.hStdError = stderr_override != nullptr ? stderr_override : log;
    }
    PROCESS_INFORMATION info{};
    const bool created =
        CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, !log_path.empty(),
                       flags, nullptr, nullptr, &startup, &info);
    if (log != nullptr) CloseHandle(log);
    if (input != nullptr) CloseHandle(input);
    if (!created) {
      return false;
    }
    process_ = info.hProcess;
    thread_ = info.hThread;
    pid_ = info.dwProcessId;
    return true;
  }

  bool Resume() { return thread_ != nullptr && ResumeThread(thread_) != DWORD(-1); }
  DWORD pid() const { return pid_; }
  DWORD Wait(DWORD timeout_ms = kProcessTimeoutMs) const {
    return WaitForSingleObject(process_, timeout_ms);
  }
  DWORD ExitCode() const {
    DWORD code = STILL_ACTIVE;
    return GetExitCodeProcess(process_, &code) ? code : STILL_ACTIVE;
  }
  bool Running() const { return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT; }
  // Ends the process without any of its own shutdown.
  bool Terminate() { return TerminateProcess(process_, 1) && Wait() == WAIT_OBJECT_0; }
  HANDLE handle() const { return process_; }

 private:
  HANDLE process_ = nullptr;
  HANDLE thread_ = nullptr;
  DWORD pid_ = 0;
};

class TestDirectory {
 public:
  TestDirectory() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    root = std::filesystem::temp_directory_path() /
           ("azookey_host_process_" + std::to_string(GetCurrentProcessId()) + "_" +
            std::to_string(stamp));
    std::filesystem::create_directories(root / "data");
  }
  TestDirectory(const TestDirectory&) = delete;
  TestDirectory& operator=(const TestDirectory&) = delete;
  ~TestDirectory() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }

  std::filesystem::path root;
};

class HostProcessTest : public ::testing::Test {
 protected:
  void SetUp() override {
    host_executable_ = azookey::core::Utf8Path(HOST_PROCESS_TEST_EXE);
    ASSERT_TRUE(std::filesystem::exists(host_executable_));
    const auto suffix = std::to_string(GetCurrentProcessId()) + "-" +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    pipe_name_ = "\\\\.\\pipe\\azookey-host-process-" + suffix;
    token_ = "host-process-token-" + suffix;
  }

  void TearDown() override {
    if (HasFailure()) std::cerr << "Host log:\n" << ReadLog(directory_.root / "host.log");
  }

  bool StartHost(const std::vector<std::wstring>& extra_args = {}) {
    auto args = CommonArgs();
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    // The Ctrl+C ignore attribute is inherited, including across a new console.
    if (!SetConsoleCtrlHandler(nullptr, FALSE)) return false;
    if (!host_.Start(host_executable_, args, CREATE_NEW_CONSOLE, directory_.root / "host.log"))
      return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (std::chrono::steady_clock::now() < deadline) {
      azookey::ipc::NamedPipeClient probe;
      if (probe.Connect(pipe_name_, 100)) return true;
      if (!host_.Running()) return false;
      Sleep(25);
    }
    return false;
  }

  std::vector<std::wstring> CommonArgs() const {
    return {L"--data-root",       directory_.root.wstring(),
            L"--learning",        LearningPath().wstring(),
            L"--user-dict",       UserDictPath().wstring(),
            L"--pipe-name",       azookey::core::Utf8Path(pipe_name_).wstring(),
            L"--handshake-token", azookey::core::Utf8Path(token_).wstring()};
  }

  std::filesystem::path LearningPath() const { return directory_.root / "data" / "learning.tsv"; }
  std::filesystem::path UserDictPath() const { return directory_.root / "data" / "user_dict.json"; }

  bool StopHost(DWORD event) {
    // The Host owns a separate console. Attach only for the signal, so no other
    // CTest or user process receives a console control event.
    const HANDLE received = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (received == nullptr) return false;
    FreeConsole();
    if (!AttachConsole(host_.pid())) {
      CloseHandle(received);
      return false;
    }
    g_control_received.store(received, std::memory_order_release);
    if (!SetConsoleCtrlHandler(IgnoreTestConsoleControl, TRUE)) {
      g_control_received.store(nullptr, std::memory_order_release);
      FreeConsole();
      CloseHandle(received);
      return false;
    }
    const bool sent = GenerateConsoleCtrlEvent(event, 0) != 0;
    const bool delivered =
        sent && WaitForSingleObject(received, kProcessTimeoutMs) == WAIT_OBJECT_0;
    const bool stopped = delivered && host_.Wait() == WAIT_OBJECT_0 && host_.ExitCode() == 0;
    // FreeConsole resets this process's handler table after delivery is known.
    FreeConsole();
    g_control_received.store(nullptr, std::memory_order_release);
    CloseHandle(received);
    return stopped;
  }

  azookey::ipc::Envelope CommitRequest(
      uint64_t id, const std::string& reading,
      azookey::core::CandidateTag tag = azookey::core::CandidateTag::None) const {
    azookey::ipc::CommitObservationRequest commit;
    commit.reading = reading;
    commit.chosen = {"chosen-" + reading, reading, 0.5, "fallback"};
    commit.chosen.tag = static_cast<uint8_t>(tag);
    commit.shown = {commit.chosen};
    commit.secure = false;
    commit.learning_allowed = true;
    commit.observation_id = "host-process-" + std::to_string(id);
    commit.timestamp_ms = 1700000000000ULL;
    azookey::ipc::Envelope request;
    request.version = 1;
    request.request_id = id;
    request.trace_id = "host-process";
    request.type = azookey::ipc::MessageType::CommitObservation;
    request.payload_json = azookey::ipc::BuildCommitObservationRequest(commit);
    return request;
  }

  bool SendCommit(azookey::ipc::NamedPipeClient* client, uint64_t id, const std::string& reading,
                  azookey::core::CandidateTag tag = azookey::core::CandidateTag::None) const {
    const auto request = CommitRequest(id, reading, tag);
    if (!client->Send(request)) return false;
    // The answer to the first commit waits for a save.
    const auto response = client->ReceiveWithTimeout(kProcessTimeoutMs);
    if (!response) return false;
    const auto parsed = azookey::ipc::ParseCommitObservationResponse(response->payload_json);
    return parsed && parsed->ok;
  }

  // The Host may load the typo store before it takes the connection and answers it.
  bool ConnectLearningClient(azookey::ipc::NamedPipeClient* client) const {
    if (!client->Connect(pipe_name_, kProcessTimeoutMs)) return false;
    azookey::ipc::HandshakeRequest handshake;
    handshake.tip_version = "host-process-test";
    handshake.client_id = "host-process-test";
    handshake.capabilities = {"secure_flag"};
    handshake.handshake_token = token_;
    azookey::ipc::Envelope request;
    request.version = 1;
    request.request_id = 1;
    request.trace_id = "host-process";
    request.type = azookey::ipc::MessageType::Handshake;
    request.payload_json = azookey::ipc::BuildHandshakeRequest(handshake);
    if (!client->Send(request)) return false;
    const auto response = client->ReceiveWithTimeout(kProcessTimeoutMs);
    if (!response) return false;
    const auto parsed = azookey::ipc::ParseHandshakeResponse(response->payload_json);
    return parsed && parsed->accepted;
  }

  bool ContainsLearning(const std::string& reading) const {
    azookey::learning::LearningStore store(LearningPath());
    if (!store.Load()) {
      std::cerr << "learning load failed: " << LearningPath() << std::endl;
      return false;
    }
    for (const auto& entry : store.All()) {
      if (entry.reading == reading && entry.surface == "chosen-" + reading) return true;
    }
    std::cerr << "learning missing " << reading << ", entries=" << store.size() << std::endl;
    if (!host_.Running()) {
      std::ifstream log(directory_.root / "host.log");
      std::cerr << log.rdbuf();
    }
    return false;
  }

  void CheckBlockedStdioWrite(std::optional<DWORD> control_event) {
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    HANDLE input_read = nullptr;
    HANDLE input_write = nullptr;
    HANDLE output_read = nullptr;
    HANDLE output_write = nullptr;
    ASSERT_TRUE(CreatePipe(&input_read, &input_write, &attributes, 128 * 1024));
    std::unique_ptr<void, decltype(&CloseHandle)> input_reader(input_read, &CloseHandle);
    std::unique_ptr<void, decltype(&CloseHandle)> input_writer(input_write, &CloseHandle);
    ASSERT_TRUE(CreatePipe(&output_read, &output_write, &attributes, 4096));
    std::unique_ptr<void, decltype(&CloseHandle)> output_reader(output_read, &CloseHandle);
    std::unique_ptr<void, decltype(&CloseHandle)> output_writer(output_write, &CloseHandle);
    ASSERT_TRUE(SetHandleInformation(input_write, HANDLE_FLAG_INHERIT, 0));
    ASSERT_TRUE(SetHandleInformation(output_read, HANDLE_FLAG_INHERIT, 0));
    DWORD output_capacity = 0;
    DWORD input_capacity = 0;
    ASSERT_TRUE(GetNamedPipeInfo(output_write, nullptr, &output_capacity, nullptr, nullptr));
    ASSERT_TRUE(GetNamedPipeInfo(input_write, nullptr, &input_capacity, nullptr, nullptr));
    ASSERT_TRUE(SetConsoleCtrlHandler(nullptr, FALSE));
    const std::vector<std::wstring> args = {L"--data-root", directory_.root.wstring(),
                                            L"--learning",  LearningPath().wstring(),
                                            L"--user-dict", UserDictPath().wstring()};
    const auto shutdown_host = azookey::core::Utf8Path(HOST_SHUTDOWN_TEST_EXE);
    ASSERT_TRUE(std::filesystem::exists(shutdown_host));
    const bool started = host_.Start(shutdown_host, args, CREATE_NEW_CONSOLE,
                                     directory_.root / "host.log", input_read, output_write);
    input_reader.reset();
    output_writer.reset();
    ASSERT_TRUE(started);

    const auto send = [&](const azookey::ipc::Envelope& request) {
      const auto serialized = azookey::ipc::Serialize(request);
      if (!serialized) return false;
      const auto line = *serialized + '\n';
      // The entire request fits in stdin's buffer even if Host has not read it.
      if (line.size() > input_capacity) return false;
      DWORD written = 0;
      return WriteFile(input_write, line.data(), static_cast<DWORD>(line.size()), &written,
                       nullptr) &&
             written == line.size();
    };
    const auto read_response = [&]() -> std::optional<azookey::ipc::Envelope> {
      std::string line;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
      while (std::chrono::steady_clock::now() < deadline && host_.Running()) {
        DWORD available = 0;
        if (!PeekNamedPipe(output_read, nullptr, 0, nullptr, &available, nullptr)) return {};
        if (available == 0) {
          Sleep(10);
          continue;
        }
        char ch = 0;
        DWORD read = 0;
        if (!ReadFile(output_read, &ch, 1, &read, nullptr) || read != 1) return {};
        if (ch == '\n') return azookey::ipc::Deserialize(line);
        line += ch;
      }
      return {};
    };
    azookey::ipc::HandshakeRequest handshake;
    handshake.tip_version = "host-process-test";
    handshake.client_id = "host-process-test";
    handshake.capabilities = {"secure_flag"};
    azookey::ipc::Envelope handshake_request;
    handshake_request.request_id = 1;
    handshake_request.trace_id = "host-process";
    handshake_request.type = azookey::ipc::MessageType::Handshake;
    handshake_request.payload_json = azookey::ipc::BuildHandshakeRequest(handshake);
    ASSERT_TRUE(send(handshake_request));
    const auto handshake_response = read_response();
    ASSERT_TRUE(handshake_response);
    const auto accepted = azookey::ipc::ParseHandshakeResponse(handshake_response->payload_json);
    ASSERT_TRUE(accepted && accepted->accepted);

    // The first observation is saved immediately, even with a long interval.
    const auto first_observation_at = std::chrono::steady_clock::now();
    ASSERT_TRUE(send(CommitRequest(2, "first-stdio")));
    const auto first_response = read_response();
    ASSERT_TRUE(first_response);
    const auto first_commit =
        azookey::ipc::ParseCommitObservationResponse(first_response->payload_json);
    ASSERT_TRUE(first_commit && first_commit->ok);
    const auto encrypted = azookey::learning::EncryptedPathFor(
        azookey::learning::LearningStoreV2PathFor(LearningPath()));
    ASSERT_TRUE(std::filesystem::exists(encrypted));
    ASSERT_TRUE(ContainsLearning("first-stdio"));
    const auto first_write = std::filesystem::last_write_time(encrypted);
    const std::string reading = "pending-stdio";
    auto pending = CommitRequest(3, reading);
    // The response echoes trace_id. Its serialized frame cannot fit in stdout,
    // so seeing a response prefix proves Dispatch completed before we stop.
    pending.trace_id.assign(64 * 1024, 'x');
    ASSERT_GT(pending.trace_id.size(), output_capacity);
    ASSERT_TRUE(send(pending));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    DWORD available = 0;
    do {
      ASSERT_TRUE(PeekNamedPipe(output_read, nullptr, 0, nullptr, &available, nullptr));
      ASSERT_TRUE(host_.Running()) << "Host exited before writing the response";
      ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "Host did not write stdio";
      if (available == 0) Sleep(10);
    } while (available == 0);
    ASSERT_LT(available, pending.trace_id.size());
    ASSERT_EQ(std::filesystem::last_write_time(encrypted), first_write);
    ASSERT_FALSE(ContainsLearning(reading));
    // Only one observation is dirty (below the count threshold). Both the
    // periodic worker and mutation-triggered interval flush use this deadline.
    const auto flush_interval = std::chrono::seconds(AZOOKEY_HOST_PROCESS_TEST_FLUSH_INTERVAL_SEC);
    ASSERT_LT(std::chrono::steady_clock::now() - first_observation_at + std::chrono::seconds(30),
              flush_interval);
    if (control_event) {
      // Keep both stdin and unread stdout open through shutdown; EOF or a broken
      // pipe must not be responsible for releasing the blocked Host.
      ASSERT_TRUE(StopHost(*control_event));
    } else {
      // Break stdout while stdin remains open: the failed response write must
      // leave the loop without requiring EOF or a console control event.
      output_reader.reset();
      ASSERT_EQ(host_.Wait(), WAIT_OBJECT_0);
      ASSERT_EQ(host_.ExitCode(), 0U);
    }
    ASSERT_LT(std::chrono::steady_clock::now() - first_observation_at, flush_interval);
    EXPECT_TRUE(ContainsLearning(reading));
    EXPECT_EQ(ReadLog(directory_.root / "host.log").find("failed to save learning store"),
              std::string::npos);
  }

  void CheckBlockedStderr(DWORD control_event, bool fail_shutdown_save = false,
                          bool model_diagnostics = false) {
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    HANDLE input_read = nullptr;
    HANDLE input_write = nullptr;
    HANDLE output_read = nullptr;
    HANDLE output_write = nullptr;
    HANDLE error_read = nullptr;
    HANDLE error_write = nullptr;
    ASSERT_TRUE(CreatePipe(&input_read, &input_write, &attributes, 128 * 1024));
    std::unique_ptr<void, decltype(&CloseHandle)> input_reader(input_read, &CloseHandle);
    std::unique_ptr<void, decltype(&CloseHandle)> input_writer(input_write, &CloseHandle);
    ASSERT_TRUE(CreatePipe(&output_read, &output_write, &attributes, 4096));
    std::unique_ptr<void, decltype(&CloseHandle)> output_reader(output_read, &CloseHandle);
    std::unique_ptr<void, decltype(&CloseHandle)> output_writer(output_write, &CloseHandle);
    ASSERT_TRUE(CreatePipe(&error_read, &error_write, &attributes, 4096));
    std::unique_ptr<void, decltype(&CloseHandle)> error_reader(error_read, &CloseHandle);
    std::unique_ptr<void, decltype(&CloseHandle)> error_writer(error_write, &CloseHandle);
    ASSERT_TRUE(SetHandleInformation(input_write, HANDLE_FLAG_INHERIT, 0));
    ASSERT_TRUE(SetHandleInformation(output_read, HANDLE_FLAG_INHERIT, 0));
    ASSERT_TRUE(SetHandleInformation(error_read, HANDLE_FLAG_INHERIT, 0));
    DWORD error_capacity = 0;
    DWORD input_capacity = 0;
    ASSERT_TRUE(GetNamedPipeInfo(error_write, nullptr, &error_capacity, nullptr, nullptr));
    ASSERT_TRUE(GetNamedPipeInfo(input_write, nullptr, &input_capacity, nullptr, nullptr));
    ASSERT_TRUE(SetConsoleCtrlHandler(nullptr, FALSE));
    auto args = CommonArgs();
    // Keep all paths and the reserved pipe name isolated, while malformed
    // envelopes exercise the stdio parser rather than the named-pipe server.
    args.push_back(L"--stdio");
    const auto shutdown_host = azookey::core::Utf8Path(
        model_diagnostics ? HOST_MODEL_DIAGNOSTIC_TEST_EXE : HOST_SHUTDOWN_TEST_EXE);
    ASSERT_TRUE(std::filesystem::exists(shutdown_host));
    const bool started =
        host_.Start(shutdown_host, args, CREATE_NEW_CONSOLE, directory_.root / "host.log",
                    input_read, output_write, error_write);
    input_reader.reset();
    output_writer.reset();
    error_writer.reset();
    ASSERT_TRUE(started);

    const auto send_line = [&](const std::string& line) {
      // A single bounded write fits even if Host is blocked and stops reading.
      if (line.size() > input_capacity) return false;
      DWORD written = 0;
      return WriteFile(input_write, line.data(), static_cast<DWORD>(line.size()), &written,
                       nullptr) &&
             written == line.size();
    };
    const auto send = [&](const azookey::ipc::Envelope& request) {
      const auto serialized = azookey::ipc::Serialize(request);
      return serialized && send_line(*serialized + '\n');
    };
    const auto read_response = [&]() -> std::optional<azookey::ipc::Envelope> {
      std::string line;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
      while (std::chrono::steady_clock::now() < deadline && host_.Running()) {
        DWORD available = 0;
        if (!PeekNamedPipe(output_read, nullptr, 0, nullptr, &available, nullptr)) return {};
        if (available == 0) {
          Sleep(10);
          continue;
        }
        char ch = 0;
        DWORD read = 0;
        if (!ReadFile(output_read, &ch, 1, &read, nullptr) || read != 1) return {};
        if (ch == '\n') return azookey::ipc::Deserialize(line);
        line += ch;
      }
      return {};
    };
    azookey::ipc::HandshakeRequest handshake;
    handshake.tip_version = "host-process-test";
    handshake.client_id = "host-process-test";
    handshake.capabilities = {"secure_flag"};
    azookey::ipc::Envelope handshake_request;
    handshake_request.request_id = 1;
    handshake_request.trace_id = "host-process";
    handshake_request.type = azookey::ipc::MessageType::Handshake;
    handshake_request.payload_json = azookey::ipc::BuildHandshakeRequest(handshake);
    ASSERT_TRUE(send(handshake_request));
    const auto handshake_response = read_response();
    ASSERT_TRUE(handshake_response);
    const auto accepted = azookey::ipc::ParseHandshakeResponse(handshake_response->payload_json);
    ASSERT_TRUE(accepted && accepted->accepted);

    const auto first_observation_at = std::chrono::steady_clock::now();
    ASSERT_TRUE(send(CommitRequest(2, "first-stderr")));
    const auto first_response = read_response();
    ASSERT_TRUE(first_response);
    const auto first_commit =
        azookey::ipc::ParseCommitObservationResponse(first_response->payload_json);
    ASSERT_TRUE(first_commit && first_commit->ok);
    const auto encrypted = azookey::learning::EncryptedPathFor(
        azookey::learning::LearningStoreV2PathFor(LearningPath()));
    ASSERT_TRUE(std::filesystem::exists(encrypted));
    ASSERT_TRUE(ContainsLearning("first-stderr"));
    const auto first_write = std::filesystem::last_write_time(encrypted);
    const std::string reading = "pending-stderr";
    ASSERT_TRUE(send(CommitRequest(3, reading)));
    const auto pending_response = read_response();
    ASSERT_TRUE(pending_response);
    const auto pending_commit =
        azookey::ipc::ParseCommitObservationResponse(pending_response->payload_json);
    ASSERT_TRUE(pending_commit && pending_commit->ok);
    ASSERT_EQ(std::filesystem::last_write_time(encrypted), first_write);
    ASSERT_FALSE(ContainsLearning(reading));

    std::unique_ptr<void, decltype(&CloseHandle)> save_blocker(nullptr, &CloseHandle);
    if (fail_shutdown_save) {
      // Deny replacement/deletion of the first successfully saved store. Keep
      // this handle open throughout every bounded shutdown save retry.
      const HANDLE blocked = CreateFileW(encrypted.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      ASSERT_NE(blocked, INVALID_HANDLE_VALUE);
      save_blocker.reset(blocked);
    }
    if (!model_diagnostics) {
      std::string malformed;
      for (int i = 0; i < 2048; ++i) malformed += "not-an-envelope\n";
      ASSERT_GT(malformed.size(), 4U * error_capacity);
      ASSERT_TRUE(send_line(malformed));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    DWORD available = 0;
    // The asynchronous writer uses raw LF. This shorter frame is also a
    // conservative bound for a synchronous CRT writer that expands to CRLF.
    const DWORD kDiagnosticFrameBytes = model_diagnostics
                                            ? sizeof("llama fixture: model load diagnostic\n") - 1
                                            : sizeof("warn: failed to parse envelope\n") - 1;
    ASSERT_GT(error_capacity, kDiagnosticFrameBytes);
    do {
      ASSERT_TRUE(PeekNamedPipe(error_read, nullptr, 0, nullptr, &available, nullptr));
      ASSERT_TRUE(host_.Running()) << "Host exited before stderr filled";
      ASSERT_LT(std::chrono::steady_clock::now(), deadline)
          << "stderr did not fill; available=" << available << " capacity=" << error_capacity;
      if (available <= error_capacity - kDiagnosticFrameBytes) Sleep(10);
    } while (available <= error_capacity - kDiagnosticFrameBytes);
    // Less than one diagnostic frame remains: a further worker write cannot
    // complete. Never drain stderr or close stdin before the control event.
    const auto flush_interval = std::chrono::seconds(AZOOKEY_HOST_PROCESS_TEST_FLUSH_INTERVAL_SEC);
    ASSERT_LT(std::chrono::steady_clock::now() - first_observation_at + std::chrono::seconds(30),
              flush_interval);
    ASSERT_TRUE(StopHost(control_event));
    ASSERT_LT(std::chrono::steady_clock::now() - first_observation_at, flush_interval);
    if (fail_shutdown_save) {
      save_blocker.reset();
      EXPECT_EQ(std::filesystem::last_write_time(encrypted), first_write);
      EXPECT_TRUE(ContainsLearning("first-stderr"));
      // Exit does not imply successful persistence: the denied save must lose
      // this pending observation, even though its diagnostic cannot be drained.
      EXPECT_FALSE(ContainsLearning(reading));
    } else {
      EXPECT_TRUE(ContainsLearning(reading));
    }
  }

  TestDirectory directory_;
  ChildProcess host_;
  std::filesystem::path host_executable_;
  std::string pipe_name_;
  std::string token_;
};

struct StartupBackendSelectionCase {
  const char* name;
  const char* preference;
  const char* source;
  bool safe_mode;
  bool cli_override;
};

// GoogleTest's default struct printer includes pointer addresses and padding,
// which makes the discovered CTest names differ between builds.
void PrintTo(const StartupBackendSelectionCase& scenario, std::ostream* output) {
  *output << scenario.name;
}

class StartupBackendSelectionTest
    : public HostProcessTest,
      public ::testing::WithParamInterface<StartupBackendSelectionCase> {};

TEST_P(StartupBackendSelectionTest, ReportsStartupDecisionThroughRealHostPipe) {
  const auto& scenario = GetParam();
  ASSERT_TRUE(directory_.root.is_absolute());
  std::filesystem::create_directories(directory_.root / "config");
  {
    std::ofstream settings(directory_.root / "config" / "settings.json");
    settings << R"({"model":{"enabled":false},"backendPreference":")" << scenario.preference
             << R"(","safeMode":{"enabled":)" << (scenario.safe_mode ? "true" : "false") << "}}";
    ASSERT_TRUE(settings.good());
  }
  ASSERT_TRUE(StartHost(scenario.cli_override ? std::vector<std::wstring>{L"--backend", L"cpu"}
                                              : std::vector<std::wstring>{}));
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  azookey::ipc::Envelope request;
  request.request_id = 2;
  request.trace_id = "startup-backend-selection";
  request.type = azookey::ipc::MessageType::QueryDiagnostics;
  request.payload_json = "{}";
  ASSERT_TRUE(client.Send(request));
  const auto response = client.ReceiveWithTimeout(2000);
  ASSERT_TRUE(response);
  const auto parsed = azookey::ipc::ParseQueryDiagnostics(response->payload_json);
  ASSERT_TRUE(parsed && parsed->backend_selection);
  EXPECT_FALSE(parsed->model_loaded);
  const auto& selection = *parsed->backend_selection;
  if (!scenario.safe_mode && !scenario.cli_override && std::string(scenario.preference) == "auto") {
    EXPECT_EQ(parsed->backend, selection.auto_backend);
  } else {
    EXPECT_EQ(parsed->backend, "cpu");
  }
  EXPECT_EQ(selection.source, scenario.source);
  EXPECT_FALSE(selection.reason.empty());
  EXPECT_FALSE(selection.auto_backend.empty());
  if (scenario.safe_mode) {
    EXPECT_EQ(parsed->fallback_state, "safe_mode");
    EXPECT_EQ(selection.auto_backend, "cpu");
    EXPECT_EQ(selection.reason, "safe_mode");
    EXPECT_FALSE(selection.adapters_known);
    EXPECT_EQ(selection.hw_gpu_count, 0u);
    EXPECT_EQ(selection.hw_ml_only_count, 0u);
    EXPECT_FALSE(selection.vulkan_loader);
    EXPECT_FALSE(selection.cuda_runtime);
    EXPECT_EQ(selection.os_build, 0u);
    EXPECT_FALSE(selection.winml_os_eligible);
    EXPECT_FALSE(selection.on_battery);
  }
  client.Disconnect();
  EXPECT_TRUE(StopHost(CTRL_BREAK_EVENT));
}

INSTANTIATE_TEST_SUITE_P(
    Startup, StartupBackendSelectionTest,
    ::testing::Values(StartupBackendSelectionCase{"Auto", "auto", "auto", false, false},
                      StartupBackendSelectionCase{"Settings", "cpu", "settings", false, false},
                      StartupBackendSelectionCase{"Cli", "cpu", "cli", false, true},
                      StartupBackendSelectionCase{"SafeMode", "auto", "auto", true, false}),
    [](const auto& info) { return info.param.name; });

TEST_F(HostProcessTest, ConcurrentIpcAndOfflineUserDictAddsPreserveAllEntries) {
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  constexpr int kPairs = 8;
  // OpenCppCoverage serializes the startup of all 16 children. Those delays
  // accumulate in the first child's wait before its CLI timeouts apply.
  constexpr DWORD kConcurrentCliWaitMs = 60000;
  // An IPC add queues behind every other writer of the dictionary lock. The
  // CLI waits for the busy pipe, the handshake and the Host's save bound
  // (DEV-1568); the process wait must cover all three so that a slow Host
  // shows up as the CLI's own error instead of a killed CLI.
  const azookey::host::UserDictCliRunOptions cli_defaults;
  ASSERT_GT(kConcurrentCliWaitMs, cli_defaults.busy_connect_timeout_ms +
                                      cli_defaults.handshake_timeout_ms +
                                      cli_defaults.command_timeout_ms);
  std::vector<std::unique_ptr<ChildProcess>> children;
  for (int i = 0; i < kPairs; ++i) {
    for (const bool offline : {false, true}) {
      auto args = CommonArgs();
      const std::string stem = offline ? "offline-" : "ipc-";
      const auto reading = stem + std::to_string(i);
      args.insert(args.end(), {L"userdict", L"add"});
      if (offline) args.push_back(L"--offline");
      args.insert(args.end(), {L"--reading", azookey::core::Utf8Path(reading).wstring(),
                               L"--surface", azookey::core::Utf8Path(reading).wstring()});
      auto child = std::make_unique<ChildProcess>();
      const auto log = directory_.root / ("cli-" + std::to_string(children.size()) + ".log");
      ASSERT_TRUE(child->Start(host_executable_, args, CREATE_NO_WINDOW | CREATE_SUSPENDED, log));
      children.push_back(std::move(child));
    }
  }
  for (const auto& child : children) ASSERT_TRUE(child->Resume());
  // DEV-1572: the Host may refuse an IPC add whose wait budget runs out under
  // load, and then writes nothing. Every add the CLI reports as done must be
  // on disk exactly once, and every add it reports as failed must be absent.
  std::vector<bool> succeeded(children.size());
  int ipc_succeeded = 0;
  int ipc_rejected = 0;
  for (size_t i = 0; i < children.size(); ++i) {
    const auto& child = children[i];
    const auto log = directory_.root / ("cli-" + std::to_string(i) + ".log");
    const bool ipc = i % 2 == 0;
    const char* route = ipc ? "ipc" : "offline";
    ASSERT_EQ(child->Wait(kConcurrentCliWaitMs), WAIT_OBJECT_0)
        << "CLI timed out: index=" << i << " via=" << route << " pid=" << child->pid() << '\n'
        << ReadLog(log);
    succeeded[i] = child->ExitCode() == 0U;
    if (ipc) {
      (succeeded[i] ? ipc_succeeded : ipc_rejected) += 1;
    } else {
      // An offline add takes the file lock with its own timeout, not the
      // Host's budget, so it still has to succeed.
      EXPECT_TRUE(succeeded[i]) << "CLI index=" << i << " via=" << route << " pid=" << child->pid()
                                << '\n'
                                << ReadLog(log);
    }
  }
  // Not a failure: shows when a slow runner starts to exhaust the budget.
  RecordProperty("ipc_rejected", ipc_rejected);
  std::cout << "ipc adds rejected by the Host: " << ipc_rejected << " of " << kPairs << '\n';
  EXPECT_GE(ipc_succeeded, 1);
  azookey::learning::UserDictionary dictionary(UserDictPath());
  ASSERT_TRUE(dictionary.Load());
  size_t expected_size = 0;
  for (size_t i = 0; i < children.size(); ++i) {
    const std::string stem = i % 2 == 0 ? "ipc-" : "offline-";
    const auto reading = stem + std::to_string(i / 2);
    const auto matches = dictionary.Lookup(reading);
    if (!succeeded[i]) {
      EXPECT_TRUE(matches.empty()) << reading << " was reported as failed but is on disk";
      continue;
    }
    ++expected_size;
    ASSERT_EQ(matches.size(), 1U) << reading;
    EXPECT_EQ(matches.front().word, reading);
  }
  EXPECT_EQ(dictionary.Size(), expected_size);
  EXPECT_EQ(expected_size + static_cast<size_t>(ipc_rejected), 2U * kPairs);
  EXPECT_TRUE(StopHost(CTRL_BREAK_EVENT));
}

struct StartLoad {
  const char* name;
  const char* file;  // On disk, in the data directory.
  const char* event;
};

// As for StartupBackendSelectionCase, the default printer would show pointers.
void PrintTo(const StartLoad& load, std::ostream* output) { *output << load.name; }

class ScopedEnvironmentValue {
 public:
  // The Hosts started later inherit the change.
  ScopedEnvironmentValue(const char* name, const char* value) : name_(name) {
    char* prior = nullptr;
    size_t length = 0;
    if (_dupenv_s(&prior, &length, name) == 0 && prior) original_ = prior;
    std::free(prior);
    applied_ = _putenv_s(name, value) == 0;
  }
  // An empty original removes the variable.
  ~ScopedEnvironmentValue() { _putenv_s(name_, original_.c_str()); }
  ScopedEnvironmentValue(const ScopedEnvironmentValue&) = delete;
  ScopedEnvironmentValue& operator=(const ScopedEnvironmentValue&) = delete;

  bool applied() const { return applied_; }

 private:
  const char* name_;
  std::string original_;
  bool applied_ = false;
};

// A Host whose structured log is on, for what a start records.
class HostStartLogTest : public HostProcessTest {
 protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(HostProcessTest::SetUp());
    ASSERT_TRUE(log_.applied() && log_level_.applied());
  }

  // The log lines of `event`, of every Host started here.
  std::vector<std::string> EventLines(const std::string& event) const {
    std::vector<std::string> lines;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory_.root / "logs", error)) {
      std::ifstream log(entry.path());
      for (std::string line; std::getline(log, line);) {
        if (line.find("\"event\":\"" + event + "\"") != std::string::npos) lines.push_back(line);
      }
    }
    return lines;
  }

  // Expects one `event` line, with this result and level.
  void ExpectOutcome(const std::string& event, const std::string& result,
                     const std::string& level) const {
    const auto lines = EventLines(event);
    ASSERT_EQ(lines.size(), 1u) << event;
    EXPECT_NE(lines[0].find("\"result\":\"" + result + "\""), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("\"level\":\"" + level + "\""), std::string::npos) << lines[0];
  }

  // Opens `path` so that nothing else can.
  static std::unique_ptr<void, decltype(&CloseHandle)> Hold(const std::filesystem::path& path) {
    return {CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr),
            &CloseHandle};
  }

  // The structured log is off by default. --data-root puts it under directory_.
  ScopedEnvironmentValue log_{"AZOOKEY_LOG", "1"};
  ScopedEnvironmentValue log_level_{"AZOOKEY_LOG_LEVEL", "info"};
};

class HostStartLoadTest : public HostStartLogTest, public ::testing::WithParamInterface<StartLoad> {
 protected:
  // The time of day of a log line, whose "ts" is "YYYY-MM-DDTHH:MM:SS.mmm...".
  static std::chrono::milliseconds TimeOfDay(const std::string& line) {
    constexpr std::string_view kKey = "\"ts\":\"";
    const auto at = line.find(kKey) + kKey.size() + std::string_view("YYYY-MM-DDT").size();
    const auto number = [&](size_t offset, size_t length) {
      return std::stoi(line.substr(at + offset, length));
    };
    return std::chrono::hours(number(0, 2)) + std::chrono::minutes(number(3, 2)) +
           std::chrono::seconds(number(6, 2)) + std::chrono::milliseconds(number(9, 3));
  }

  // From the log line before `event` to that of `event`.
  std::optional<std::chrono::milliseconds> TimeBefore(const std::string& event) const {
    for (const auto& entry : std::filesystem::directory_iterator(directory_.root / "logs")) {
      std::ifstream log(entry.path());
      std::string previous;
      for (std::string line; std::getline(log, line); previous = line) {
        if (line.find("\"event\":\"" + event + "\"") == std::string::npos) continue;
        if (previous.empty()) return std::nullopt;
        const auto elapsed = TimeOfDay(line) - TimeOfDay(previous);
        // The day changed in between.
        return elapsed < std::chrono::milliseconds::zero() ? elapsed + std::chrono::hours(24)
                                                           : elapsed;
      }
    }
    return std::nullopt;
  }
};

INSTANTIATE_TEST_SUITE_P(
    Stores, HostStartLoadTest,
    ::testing::Values(StartLoad{"Learning", "learning.v2.tsv.enc", "learning_load"},
                      StartLoad{"UserDictionary", "user_dict.json.enc", "user_dictionary_load"},
                      StartLoad{"Typo", "typo_learning.v2.db.enc", "typo_store_load"},
                      StartLoad{"AutoWord", "auto_words.tsv.enc", "auto_word_store_load"},
                      StartLoad{"English", "english_learning.v2.tsv.enc", "english_learning_load"}),
    [](const auto& param) { return param.param.name; });

// Every load of a start waits for a held file (learning-data-management-spec
// section 11.1). Only the lower bound of the wait is checked, so a slow machine
// cannot fail this.
TEST_P(HostStartLoadTest, WaitsForAHeldFile) {
  const auto path = directory_.root / "data" / GetParam().file;
  std::ofstream(path, std::ios::binary) << "held";
  const auto holder = Hold(path);
  ASSERT_NE(holder.get(), INVALID_HANDLE_VALUE);

  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";

  const auto waited = TimeBefore(GetParam().event);
  ASSERT_TRUE(waited.has_value());
  EXPECT_GE(waited->count(), 450);
}

struct LearningFile {
  const char* name;
  const char* file;  // On disk, in the data directory; empty when there is none.
  const char* event;
  const char* result;
  const char* level;
};

void PrintTo(const LearningFile& file, std::ostream* output) { *output << file.name; }

class HostLearningLoadLogTest : public HostStartLogTest,
                                public ::testing::WithParamInterface<LearningFile> {};

INSTANTIATE_TEST_SUITE_P(
    Files, HostLearningLoadLogTest,
    ::testing::Values(
        LearningFile{"V2Encrypted", "learning.v2.tsv.enc", "learning_load", "error", "warn"},
        LearningFile{"V2Plain", "learning.v2.tsv", "learning_load", "error", "warn"},
        LearningFile{"M7Encrypted", "learning.tsv.enc", "learning_load", "error", "warn"},
        LearningFile{"M7Plain", "learning.tsv", "learning_load", "error", "warn"},
        LearningFile{"V2Backup", "learning.v2.tsv.bak", "learning_load", "error", "warn"},
        LearningFile{"M7Backup", "learning.tsv.bak", "learning_load", "error", "warn"},
        LearningFile{"None", "", "learning_load", "missing", "info"},
        LearningFile{"English", "english_learning.v2.tsv.enc", "english_learning_load", "error",
                     "warn"},
        LearningFile{"EnglishBackup", "english_learning.v2.tsv.bak", "english_learning_load",
                     "error", "warn"},
        LearningFile{"EnglishNone", "", "english_learning_load", "missing", "info"}),
    [](const auto& param) { return param.param.name; });

// A learning file that is there but cannot be read stops the saves, so the
// start records an error, not a store that has not been written yet. So does a
// backup left alone by an unfinished migration (DEV-2910).
TEST_P(HostLearningLoadLogTest, SaysWhetherAFileCouldNotBeRead) {
  const auto& scenario = GetParam();
  std::unique_ptr<void, decltype(&CloseHandle)> holder(nullptr, &CloseHandle);
  if (*scenario.file != '\0') {
    const auto path = directory_.root / "data" / scenario.file;
    std::ofstream(path, std::ios::binary) << "held";
    holder = Hold(path);
    ASSERT_NE(holder.get(), INVALID_HANDLE_VALUE);
  }

  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";

  ExpectOutcome(scenario.event, scenario.result, scenario.level);
}

// Nor can the start tell whether a file is there when its status cannot be
// read. A junction to itself fails that way without any special privilege.
TEST_F(HostStartLogTest, ALearningFileWhoseStatusCannotBeReadIsAnError) {
  for (const auto* name : {L"learning.v2.tsv.enc", L"english_learning.v2.tsv.enc"}) {
    const auto path = directory_.root / "data" / name;
    const auto command =
        L"cmd.exe /c mklink /J \"" + path.native() + L"\" \"" + path.native() + L"\" >nul 2>&1";
    if (_wsystem(command.c_str()) != 0) GTEST_SKIP() << "could not create a junction here";
    std::error_code error;
    ASSERT_FALSE(std::filesystem::exists(path, error));
    ASSERT_TRUE(error);
  }

  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";

  ExpectOutcome("learning_load", "error", "warn");
  ExpectOutcome("english_learning_load", "error", "warn");
}

// The typo load that waits for the pipe is recorded too, once (DEV-2958).
TEST_F(HostStartLogTest, TheTypoMigrationIsRecorded) {
  std::ofstream(directory_.root / "data" / "typo_corrections.tsv", std::ios::binary)
      << "# azookey-typo-correction-tsv escaped=1\nこんちには\tこんにちは\t3 1700000000\n";

  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));

  ExpectOutcome("typo_store_load", "ok", "info");
  const auto lines = EventLines("typo_store_load");
  ASSERT_FALSE(lines.empty());
  EXPECT_NE(lines[0].find("\"migrated_pairs\":1"), std::string::npos) << lines[0];
}

class HostAutoWordPruneTest : public HostStartLogTest {
 protected:
  std::filesystem::path AutoWordPath() const { return directory_.root / "data" / "auto_words.tsv"; }

  // Saves a pending word last seen in 1970, which a start sweeps, and `fresh`
  // if given, as another writer of the file would.
  bool SaveWords(const char* fresh = nullptr) const {
    azookey::learning::AutoWordStore store(AutoWordPath());
    store.Observe("expired", "expired", 1, 100, false);
    if (fresh) {
      const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
      store.Observe(fresh, fresh, static_cast<uint64_t>(now), 100, false);
    }
    return store.Save();
  }

  // The surfaces on disk, or nullopt when the file cannot be read.
  std::optional<std::vector<std::string>> SavedWords() const {
    azookey::learning::AutoWordStore store(AutoWordPath());
    if (!store.Load()) return std::nullopt;
    std::vector<std::string> surfaces;
    for (const auto& word : store.All()) surfaces.push_back(word.surface);
    return surfaces;
  }
};

// The Host that serves sweeps the words that were never confirmed, and saves.
TEST_F(HostAutoWordPruneTest, TheServingHostSavesTheSweep) {
  ASSERT_TRUE(SaveWords("fresh"));
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  const std::vector<std::string> kept = {"fresh"};
  // The save follows the start of the pipe server.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (SavedWords() != kept && std::chrono::steady_clock::now() < deadline) Sleep(50);
  EXPECT_EQ(SavedWords(), kept);
}

TEST_F(HostAutoWordPruneTest, AStdioHostSavesTheSweep) {
  ASSERT_TRUE(SaveWords("fresh"));
  const std::vector<std::wstring> args = {L"--data-root", directory_.root.wstring(),
                                          L"--learning",  LearningPath().wstring(),
                                          L"--user-dict", UserDictPath().wstring()};
  // Its stdin is NUL, so it ends as soon as it reads.
  ASSERT_TRUE(host_.Start(host_executable_, args, CREATE_NO_WINDOW, directory_.root / "host.log"));
  ASSERT_EQ(host_.Wait(), WAIT_OBJECT_0);
  EXPECT_EQ(host_.ExitCode(), 0u);
  EXPECT_EQ(SavedWords(), std::vector<std::string>{"fresh"});
}

// DEV-2706: a second Host loads the words, then finds the pipe taken and ends.
// What the first one saved in between stays.
TEST_F(HostAutoWordPruneTest, AHostThatCannotServeKeepsTheWordsOfTheOneThatDoes) {
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  const auto loads = EventLines("auto_word_store_load").size();
  ASSERT_TRUE(SaveWords());
  // The second Host waits for this file after it has loaded the words, which
  // leaves the time to save another one.
  const auto english = directory_.root / "data" / "english_learning.v2.tsv.enc";
  std::ofstream(english, std::ios::binary) << "held";
  const auto holder = Hold(english);
  ASSERT_NE(holder.get(), INVALID_HANDLE_VALUE);
  ChildProcess second;
  ASSERT_TRUE(second.Start(host_executable_, CommonArgs(), CREATE_NO_WINDOW,
                           directory_.root / "second.log"));
  const auto loaded = [&] { return EventLines("auto_word_store_load").size() > loads; };
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kProcessTimeoutMs);
  while (!loaded()) {
    // It may have logged the load and ended since the log was read.
    ASSERT_TRUE(second.Running() || loaded()) << ReadLog(directory_.root / "second.log");
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the second Host did not load";
    Sleep(5);
  }
  // Stands in for the first Host.
  ASSERT_TRUE(SaveWords("fresh"));

  ASSERT_EQ(second.Wait(), WAIT_OBJECT_0);
  EXPECT_EQ(second.ExitCode(), 2u) << ReadLog(directory_.root / "second.log");
  EXPECT_EQ(SavedWords(), (std::vector<std::string>{"expired", "fresh"}));
}

// A named pipe that a Host is given as its --mock-dict. The Host reads that file after it has
// loaded every store and before it tries to take its own pipe, so it stops there until Release.
class StartGate {
 public:
  explicit StartGate(const std::string& name)
      : name_(azookey::core::Utf8Path(name).wstring()),
        pipe_(CreateNamedPipeW(
            name_.c_str(),
            PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE, 1, 0, 0, 0, nullptr)),
        opened_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~StartGate() {
    Release();
    if (opened_ != nullptr) CloseHandle(opened_);
  }
  StartGate(const StartGate&) = delete;
  StartGate& operator=(const StartGate&) = delete;

  const std::wstring& name() const { return name_; }

  // Whether `host` got to the gate. False when it ended first.
  bool WaitFor(const ChildProcess& host) {
    if (pipe_ == INVALID_HANDLE_VALUE || opened_ == nullptr) return false;
    OVERLAPPED connect{};
    connect.hEvent = opened_;
    if (ConnectNamedPipe(pipe_, &connect)) return true;
    if (GetLastError() == ERROR_PIPE_CONNECTED) return true;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    const HANDLE either[] = {opened_, host.handle()};
    if (WaitForMultipleObjects(2, either, FALSE, kProcessTimeoutMs) == WAIT_OBJECT_0) return true;
    CancelIoEx(pipe_, &connect);
    DWORD transferred = 0;
    GetOverlappedResult(pipe_, &connect, &transferred, TRUE);
    return false;
  }

  // The Host reads the end of the file and goes on.
  void Release() {
    if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
    pipe_ = INVALID_HANDLE_VALUE;
  }

 private:
  std::wstring name_;
  HANDLE pipe_;
  HANDLE opened_;
};

// DEV-2911: Hosts that start while the learning is still in the M7 files. Loading those leaves the
// store unsaved, so the next save writes the v2 file even without any new learning.
class HostM7LearningTest : public HostProcessTest {
 protected:
  using Surfaces = std::vector<std::string>;

  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(HostProcessTest::SetUp());
    const auto now = std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
    for (const auto& path : {LearningPath(), EnglishPath()}) {
      ASSERT_TRUE(azookey::learning::WriteProtectedText(path, "m7\tchosen-m7\t0.8 " + now + "\n",
                                                        azookey::learning::DpapiCrypto()));
    }
  }

  std::filesystem::path EnglishPath() const {
    return directory_.root / "data" / "english_learning.tsv";
  }

  static std::filesystem::path V2File(const std::filesystem::path& path) {
    return azookey::learning::EncryptedPathFor(azookey::learning::LearningStoreV2PathFor(path));
  }

  // The learned surfaces in the v2 file, or nullopt when there is none.
  static std::optional<Surfaces> SavedInV2(const std::filesystem::path& path) {
    if (!std::filesystem::exists(V2File(path))) return std::nullopt;
    azookey::learning::LearningStore store(path);
    if (!store.LoadReadOnly()) return std::nullopt;
    Surfaces surfaces;
    for (const auto& entry : store.All()) surfaces.push_back(entry.surface);
    std::sort(surfaces.begin(), surfaces.end());
    return surfaces;
  }

  // Both channels save on this first commit, before they answer.
  bool CommitToBoth(azookey::ipc::NamedPipeClient* client) const {
    return SendCommit(client, 2, "new") &&
           SendCommit(client, 3, "new", azookey::core::CandidateTag::English);
  }

  // --model saves the learning before it loads the model, here one that does not exist.
  std::vector<std::wstring> MissingModel() const {
    return {L"--model", (directory_.root / "missing.gguf").wstring()};
  }

  const Surfaces kM7{"chosen-m7"};
  const Surfaces kM7AndNew{"chosen-m7", "chosen-new"};
};

class HostM7DuplicateTest : public HostM7LearningTest,
                            public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(Saves, HostM7DuplicateTest, ::testing::Bool(), [](const auto& param) {
  return param.param ? "BeforeAModelLoad" : "AtTheEnd";
});

// A second Host reads the M7 files, the first one saves what it learned to v2, and then the second
// one finds the pipe taken and ends. What the first one saved stays.
TEST_P(HostM7DuplicateTest, AHostThatCannotServeKeepsWhatTheOtherOneLearned) {
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  ASSERT_FALSE(std::filesystem::exists(V2File(LearningPath())));
  ASSERT_FALSE(std::filesystem::exists(V2File(EnglishPath())));

  StartGate gate(pipe_name_ + "-gate");
  auto args = CommonArgs();
  args.insert(args.end(), {L"--mock-dict", gate.name()});
  if (GetParam()) {
    for (const auto& arg : MissingModel()) args.push_back(arg);
  }
  ChildProcess second;
  ASSERT_TRUE(
      second.Start(host_executable_, args, CREATE_NO_WINDOW, directory_.root / "second.log"));
  ASSERT_TRUE(gate.WaitFor(second)) << ReadLog(directory_.root / "second.log");

  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  ASSERT_TRUE(CommitToBoth(&client));
  ASSERT_EQ(SavedInV2(LearningPath()), kM7AndNew);
  ASSERT_EQ(SavedInV2(EnglishPath()), kM7AndNew);

  gate.Release();
  ASSERT_EQ(second.Wait(), WAIT_OBJECT_0);
  EXPECT_EQ(second.ExitCode(), 2u) << ReadLog(directory_.root / "second.log");
  EXPECT_EQ(SavedInV2(LearningPath()), kM7AndNew);
  EXPECT_EQ(SavedInV2(EnglishPath()), kM7AndNew);
}

// A Host that cannot take the pipe leaves the files as it found them.
TEST_F(HostM7LearningTest, AHostThatCannotServeDoesNotMigrate) {
  const HANDLE taken = CreateNamedPipeW(azookey::core::Utf8Path(pipe_name_).c_str(),
                                        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                        PIPE_TYPE_BYTE, 1, 0, 0, 0, nullptr);
  ASSERT_NE(taken, INVALID_HANDLE_VALUE);
  const std::unique_ptr<void, decltype(&CloseHandle)> owner(taken, &CloseHandle);
  ASSERT_TRUE(
      host_.Start(host_executable_, CommonArgs(), CREATE_NO_WINDOW, directory_.root / "host.log"));
  ASSERT_EQ(host_.Wait(), WAIT_OBJECT_0);
  EXPECT_EQ(host_.ExitCode(), 2u);
  for (const auto& path : {LearningPath(), EnglishPath()}) {
    EXPECT_FALSE(std::filesystem::exists(V2File(path)));
    EXPECT_TRUE(std::filesystem::exists(azookey::learning::EncryptedPathFor(path)));
  }
}

// The only Host migrates when it ends, even if it learned nothing and no client ever came.
TEST_F(HostM7LearningTest, AHostThatServedMigratesAtTheEnd) {
  const auto log = directory_.root / "host.log";
  ASSERT_TRUE(host_.Start(host_executable_, CommonArgs(), CREATE_NEW_CONSOLE, log));
  // StartHost would connect.
  const auto listening = [&] {
    return ReadLog(log).find("named pipe listening") != std::string::npos;
  };
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kProcessTimeoutMs);
  while (!listening()) {
    ASSERT_TRUE(host_.Running());
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the Host did not listen";
    Sleep(25);
  }
  EXPECT_EQ(SavedInV2(LearningPath()), std::nullopt);
  EXPECT_EQ(SavedInV2(EnglishPath()), std::nullopt);
  ASSERT_TRUE(StopHost(CTRL_BREAK_EVENT));
  for (const auto& path : {LearningPath(), EnglishPath()}) {
    EXPECT_EQ(SavedInV2(path), kM7);
    EXPECT_FALSE(std::filesystem::exists(azookey::learning::EncryptedPathFor(path)));
  }
}

// The save before a model load comes before the pipe, so it waits for that. It still does not wait
// for the end, which a Host that is killed never gets to.
TEST_F(HostM7LearningTest, AModelLoadStillMigratesOnceTheHostServes) {
  ASSERT_TRUE(StartHost(MissingModel()))
      << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (SavedInV2(LearningPath()) != kM7 && std::chrono::steady_clock::now() < deadline) Sleep(50);
  EXPECT_EQ(SavedInV2(LearningPath()), kM7);
  EXPECT_TRUE(host_.Running());
}

// What a Host that serves has saved outlives a kill, together with the M7 rows.
TEST_F(HostM7LearningTest, AKilledHostKeepsWhatItSaved) {
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  ASSERT_TRUE(CommitToBoth(&client));
  ASSERT_TRUE(host_.Terminate());
  EXPECT_EQ(SavedInV2(LearningPath()), kM7AndNew);
  EXPECT_EQ(SavedInV2(EnglishPath()), kM7AndNew);
}

// DEV-2958: Hosts that start while the typo v2 store has yet to be written, by the migration from
// the v1 store or in the place of a corrupt file.
class HostTypoStoreTest : public HostProcessTest {
 protected:
  using Pairs = std::vector<std::string>;

  std::filesystem::path V1Path() const { return directory_.root / "data" / "typo_corrections.tsv"; }
  std::filesystem::path V2Path() const { return directory_.root / "data" / "typo_learning.v2.db"; }
  static std::filesystem::path Stored(const std::filesystem::path& path) {
    return azookey::learning::EncryptedPathFor(path);
  }

  static uint64_t Now() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
  }

  // A v1 store that is still plaintext. A load that migrates it encrypts it first.
  bool WriteV1() const {
    std::ofstream v1(V1Path(), std::ios::binary);
    v1 << "# azookey-typo-correction-tsv escaped=1\nこんちには\tこんにちは\t3 " << Now() << "\n";
    return v1.good();
  }

  bool WriteCorruptV2() const {
    return azookey::learning::WriteProtectedText(V2Path(), "not a database",
                                                 azookey::learning::DpapiCrypto());
  }

  static std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  }

  // The corrected readings that the next Host starts with.
  Pairs LearnedAtTheNextStart() const {
    azookey::learning::TypoLearningStore store(V1Path());
    EXPECT_EQ(store.Load(Now()).mode, azookey::learning::TypoLearningMode::V2);
    Pairs readings;
    for (const auto& pair : store.ReadingPairs()) readings.push_back(pair.correct_reading);
    std::sort(readings.begin(), readings.end());
    return readings;
  }

  std::optional<azookey::ipc::QueryDiagnosticsPayload> Diagnostics(
      azookey::ipc::NamedPipeClient* client) const {
    azookey::ipc::Envelope request;
    request.version = 1;
    request.request_id = 3;
    request.trace_id = "host-process";
    request.type = azookey::ipc::MessageType::QueryDiagnostics;
    request.payload_json = "{}";
    if (!client->Send(request)) return std::nullopt;
    const auto response = client->ReceiveWithTimeout(kProcessTimeoutMs);
    if (!response) return std::nullopt;
    return azookey::ipc::ParseQueryDiagnostics(response->payload_json);
  }

  // The Host saves the first observation as it takes it. That one has no reply, but the next
  // request of the connection is answered after it.
  bool ObserveTypo(azookey::ipc::NamedPipeClient* client) const {
    azookey::ipc::ObserveTypoRequest typo;
    typo.wrong_reading = "ありがとお";
    typo.correct_reading = "ありがとう";
    typo.secure = false;
    typo.learning_allowed = true;
    azookey::ipc::Envelope request;
    request.version = 1;
    request.request_id = 2;
    request.trace_id = "host-process";
    request.type = azookey::ipc::MessageType::ObserveTypo;
    request.payload_json = azookey::ipc::BuildObserveTypoRequest(typo);
    return client->Send(request) && Diagnostics(client).has_value();
  }

  const Pairs kV1{"こんにちは"};
  const Pairs kV1AndNew{"ありがとう", "こんにちは"};
};

class HostTypoDuplicateTest : public HostTypoStoreTest,
                              public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(Stores, HostTypoDuplicateTest, ::testing::Bool(),
                         [](const auto& param) { return param.param ? "CorruptV2" : "NoV2"; });

// A second Host finds the v2 store missing or corrupt, the first one saves what it learned there,
// and then the second one finds the pipe taken and ends. What the first one saved stays.
TEST_P(HostTypoDuplicateTest, AHostThatCannotServeKeepsTheStoreTheOtherOneSaved) {
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  ASSERT_TRUE(ObserveTypo(&client));
  const auto saved = ReadFile(Stored(V2Path()));
  ASSERT_FALSE(saved.empty());

  // Back to the files before that save. While the test has the lock of the v2 file, nobody writes
  // it, so a second Host that means to stops right before that.
  ASSERT_TRUE(std::filesystem::remove(Stored(V2Path())));
  if (GetParam()) ASSERT_TRUE(WriteCorruptV2());
  ASSERT_TRUE(WriteV1());
  auto lock = azookey::learning::AcquireExclusiveFileLockForPath(Stored(V2Path()));
  ASSERT_TRUE(lock.has_value());
  ChildProcess second;
  ASSERT_TRUE(second.Start(host_executable_, CommonArgs(), CREATE_NO_WINDOW,
                           directory_.root / "second.log"));
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kProcessTimeoutMs);
  while (second.Running() && !std::filesystem::exists(Stored(V1Path()))) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the second Host did not get there";
    Sleep(5);
  }
  // The save of the first Host lands here.
  {
    std::ofstream v2(Stored(V2Path()), std::ios::binary | std::ios::trunc);
    v2 << saved;
    ASSERT_TRUE(v2.good());
  }
  lock.reset();

  ASSERT_EQ(second.Wait(), WAIT_OBJECT_0);
  EXPECT_EQ(second.ExitCode(), 2u) << ReadLog(directory_.root / "second.log");
  EXPECT_EQ(ReadFile(Stored(V2Path())), saved);
  // It did not touch the v1 store nor copy the corrupt file either.
  EXPECT_TRUE(std::filesystem::exists(V1Path()));
  EXPECT_FALSE(std::filesystem::exists(Stored(V1Path())));
  for (const auto& entry : std::filesystem::directory_iterator(V2Path().parent_path())) {
    EXPECT_EQ(entry.path().filename().string().find(".corrupt-"), std::string::npos)
        << entry.path().filename();
  }
  EXPECT_EQ(LearnedAtTheNextStart(), kV1AndNew);
}

struct TypoStart {
  const char* name;
  bool v1;
  bool corrupt_v2;
};

void PrintTo(const TypoStart& start, std::ostream* output) { *output << start.name; }

class HostTypoServingTest : public HostTypoStoreTest,
                            public ::testing::WithParamInterface<TypoStart> {};

INSTANTIATE_TEST_SUITE_P(Stores, HostTypoServingTest,
                         ::testing::Values(TypoStart{"V1", true, false},
                                           TypoStart{"CorruptV2", true, true},
                                           TypoStart{"V2", false, false}),
                         [](const auto& param) { return param.param.name; });

// The Host that serves has the store ready, migrated or made again if need be, before it answers
// anything, and learns on top of it.
TEST_P(HostTypoServingTest, AHostThatServesLearnsOnTopOfWhatWasThere) {
  const auto& start = GetParam();
  ASSERT_TRUE(WriteV1());
  if (!start.v1) ASSERT_EQ(LearnedAtTheNextStart(), kV1);  // Migrates it here.
  if (start.corrupt_v2) ASSERT_TRUE(WriteCorruptV2());

  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  EXPECT_TRUE(std::filesystem::exists(Stored(V2Path())));
  EXPECT_FALSE(std::filesystem::exists(V1Path()));
  EXPECT_FALSE(std::filesystem::exists(Stored(V1Path())));
  const auto diagnostics = Diagnostics(&client);
  ASSERT_TRUE(diagnostics.has_value());
  EXPECT_EQ(diagnostics->typo_store_rebuilt, start.corrupt_v2);
  ASSERT_TRUE(ObserveTypo(&client));
  ASSERT_TRUE(host_.Terminate());
  EXPECT_EQ(LearnedAtTheNextStart(), kV1AndNew);
}

// The migration does not wait for a client.
TEST_F(HostTypoStoreTest, AHostThatServesMigratesWithoutAClient) {
  ASSERT_TRUE(WriteV1());
  // StartHost would connect.
  ASSERT_TRUE(
      host_.Start(host_executable_, CommonArgs(), CREATE_NO_WINDOW, directory_.root / "host.log"));
  // The last step of the migration.
  const auto backup = Stored(directory_.root / "data" / "typo_corrections.v1.tsv.bak");
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kProcessTimeoutMs);
  while (!std::filesystem::exists(backup)) {
    ASSERT_TRUE(host_.Running());
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the Host did not migrate";
    Sleep(25);
  }
  EXPECT_TRUE(std::filesystem::exists(Stored(V2Path())));
}

// Holds a file, and lets go of it once a reader that was refused tries again. A batch oplock tells
// of each attempt to open the data: the system keeps the attempt waiting for the holder's answer.
class HeldUntilRetried {
 public:
  explicit HeldUntilRetried(const std::filesystem::path& path)
      : file_(CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                          FILE_FLAG_OVERLAPPED, nullptr),
              &CloseHandle) {}
  ~HeldUntilRetried() { Release(); }
  HeldUntilRetried(const HeldUntilRetried&) = delete;
  HeldUntilRetried& operator=(const HeldUntilRetried&) = delete;

  bool Watch() {
    return file_.get() != INVALID_HANDLE_VALUE &&
           watched_.Start(file_.get(), FSCTL_REQUEST_BATCH_OPLOCK);
  }

  // A refused attempt comes back at once as it meets the next watch. A reader that tries again
  // waits 10 ms in between, which tells the two apart; a shorter gap only means to watch on.
  bool ReleaseOnRetry() {
    constexpr std::chrono::milliseconds kRetryGap(5);
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(kProcessTimeoutMs);
    std::optional<Clock::time_point> watched_since;
    while (Clock::now() < deadline && watched_.Finished(kProcessTimeoutMs)) {
      if (watched_since && Clock::now() - *watched_since >= kRetryGap) {
        Release();
        return true;
      }
      // The answer that keeps the file open, so the attempt meets the share mode.
      Request answer;
      if (!answer.Start(file_.get(), FSCTL_OPLOCK_BREAK_ACK_NO_2) ||
          !answer.Finished(kProcessTimeoutMs)) {
        return false;
      }
      // Not granted while an attempt is on its way.
      while (!Watch()) {
        if (Clock::now() >= deadline) return false;
        std::this_thread::yield();
      }
      watched_since = Clock::now();
    }
    return false;
  }

 private:
  // One overlapped control request. The system writes to it until it ends.
  class Request {
   public:
    Request() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr), &CloseHandle) {}
    ~Request() { Cancel(); }
    Request(const Request&) = delete;
    Request& operator=(const Request&) = delete;

    bool Start(HANDLE file, DWORD code) {
      Cancel();
      overlapped_ = {};
      overlapped_.hEvent = event_.get();
      pending_ = DeviceIoControl(file, code, nullptr, 0, nullptr, 0, nullptr, &overlapped_) ||
                 GetLastError() == ERROR_IO_PENDING;
      if (pending_) file_ = file;
      return pending_;
    }
    bool Finished(DWORD timeout_ms) {
      if (!pending_ || WaitForSingleObject(event_.get(), timeout_ms) != WAIT_OBJECT_0) return false;
      pending_ = false;
      DWORD bytes = 0;
      return GetOverlappedResult(file_, &overlapped_, &bytes, FALSE);
    }
    void Cancel() {
      if (!pending_) return;
      pending_ = false;
      CancelIoEx(file_, &overlapped_);
      DWORD bytes = 0;
      GetOverlappedResult(file_, &overlapped_, &bytes, TRUE);
    }

   private:
    std::unique_ptr<void, decltype(&CloseHandle)> event_;
    HANDLE file_ = nullptr;
    OVERLAPPED overlapped_{};
    bool pending_ = false;
  };

  void Release() {
    watched_.Cancel();
    if (file_.get() != INVALID_HANDLE_VALUE) file_.reset();
  }

  std::unique_ptr<void, decltype(&CloseHandle)> file_;
  Request watched_;
};

// A corrupt v2 store is made again from the v1 backup even when that is held for a moment after
// the other stores used up the time a start waits. An empty store made instead would hide the
// backup from then on.
TEST_F(HostTypoStoreTest, ARebuildWaitsForTheBackupAfterTheOtherStoresWaited) {
  ASSERT_TRUE(WriteV1());
  ASSERT_EQ(LearnedAtTheNextStart(), kV1);  // Migrates it here, which leaves the backup.
  ASSERT_TRUE(WriteCorruptV2());
  const auto english = directory_.root / "data" / "english_learning.v2.tsv.enc";
  std::ofstream(english, std::ios::binary) << "held";
  const std::unique_ptr<void, decltype(&CloseHandle)> english_holder(
      CreateFileW(english.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                  nullptr),
      &CloseHandle);
  ASSERT_NE(english_holder.get(), INVALID_HANDLE_VALUE);
  HeldUntilRetried backup(Stored(directory_.root / "data" / "typo_corrections.v1.tsv.bak"));
  ASSERT_TRUE(backup.Watch());

  ASSERT_TRUE(
      host_.Start(host_executable_, CommonArgs(), CREATE_NO_WINDOW, directory_.root / "host.log"));
  ASSERT_TRUE(backup.ReleaseOnRetry()) << "the Host gave the backup up";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  const auto diagnostics = Diagnostics(&client);
  ASSERT_TRUE(diagnostics.has_value());
  EXPECT_TRUE(diagnostics->typo_store_rebuilt);
  ASSERT_TRUE(host_.Terminate());
  EXPECT_EQ(LearnedAtTheNextStart(), kV1);
}

// A stdio Host takes no pipe, so it migrates as it starts.
TEST_F(HostTypoStoreTest, AStdioHostMigrates) {
  ASSERT_TRUE(WriteV1());
  const std::vector<std::wstring> args = {L"--data-root", directory_.root.wstring(),
                                          L"--learning",  LearningPath().wstring(),
                                          L"--user-dict", UserDictPath().wstring()};
  // Its stdin is NUL, so it ends as soon as it reads.
  ASSERT_TRUE(host_.Start(host_executable_, args, CREATE_NO_WINDOW, directory_.root / "host.log"));
  ASSERT_EQ(host_.Wait(), WAIT_OBJECT_0);
  EXPECT_EQ(host_.ExitCode(), 0u);
  EXPECT_TRUE(std::filesystem::exists(Stored(V2Path())));
  EXPECT_FALSE(std::filesystem::exists(Stored(V1Path())));
  EXPECT_EQ(LearnedAtTheNextStart(), kV1);
}

TEST_F(HostProcessTest, CtrlCFlushesPendingLearning) {
  // Simulate a CTest launcher that passes the inheritable Ctrl+C ignore flag.
  ASSERT_TRUE(SetConsoleCtrlHandler(nullptr, TRUE));
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  ASSERT_TRUE(SendCommit(&client, 2, "first-c"));
  const auto encrypted = azookey::learning::EncryptedPathFor(
      azookey::learning::LearningStoreV2PathFor(LearningPath()));
  ASSERT_TRUE(std::filesystem::exists(encrypted));
  const auto first_write = std::filesystem::last_write_time(encrypted);
  Sleep(250);
  ASSERT_TRUE(SendCommit(&client, 3, "pending-c"));
  ASSERT_EQ(std::filesystem::last_write_time(encrypted), first_write)
      << "observation flushed before control event";
  client.Disconnect();
  ASSERT_TRUE(StopHost(CTRL_C_EVENT));
  EXPECT_TRUE(ContainsLearning("pending-c"));
}

TEST_F(HostProcessTest, CtrlBreakFlushesPendingLearning) {
  ASSERT_TRUE(StartHost()) << "Host failed to listen (exit=" << host_.ExitCode() << ")";
  azookey::ipc::NamedPipeClient client;
  ASSERT_TRUE(ConnectLearningClient(&client));
  ASSERT_TRUE(SendCommit(&client, 2, "first-break"));
  const auto encrypted = azookey::learning::EncryptedPathFor(
      azookey::learning::LearningStoreV2PathFor(LearningPath()));
  ASSERT_TRUE(std::filesystem::exists(encrypted));
  const auto first_write = std::filesystem::last_write_time(encrypted);
  Sleep(250);
  ASSERT_TRUE(SendCommit(&client, 3, "pending-break"));
  ASSERT_EQ(std::filesystem::last_write_time(encrypted), first_write)
      << "observation flushed before control event";
  client.Disconnect();
  ASSERT_TRUE(StopHost(CTRL_BREAK_EVENT));
  EXPECT_TRUE(ContainsLearning("pending-break"));
}

TEST_F(HostProcessTest, CtrlBreakUnblocksStdioRead) {
  // Keep stdin open so only the control event can end the Host's blocking read.
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
  HANDLE read_end = nullptr;
  HANDLE write_end = nullptr;
  ASSERT_TRUE(CreatePipe(&read_end, &write_end, &attributes, 0));
  std::unique_ptr<void, decltype(&CloseHandle)> reader(read_end, &CloseHandle);
  std::unique_ptr<void, decltype(&CloseHandle)> writer(write_end, &CloseHandle);
  ASSERT_TRUE(SetHandleInformation(write_end, HANDLE_FLAG_INHERIT, 0));
  ASSERT_TRUE(SetConsoleCtrlHandler(nullptr, FALSE));
  const std::vector<std::wstring> args = {L"--data-root", directory_.root.wstring(),
                                          L"--learning",  LearningPath().wstring(),
                                          L"--user-dict", UserDictPath().wstring()};
  const auto log = directory_.root / "host.log";
  const bool started = host_.Start(host_executable_, args, CREATE_NEW_CONSOLE, log, read_end);
  reader.reset();
  ASSERT_TRUE(started);
  // The Host reports a malformed line only from the stdio loop, after the
  // console control handler is registered.
  constexpr char kMalformedLine[] = "not-an-envelope\n";
  DWORD written = 0;
  ASSERT_TRUE(WriteFile(write_end, kMalformedLine, sizeof(kMalformedLine) - 1, &written, nullptr));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
  while (ReadLog(log).find("warn: failed to parse envelope") == std::string::npos) {
    ASSERT_TRUE(host_.Running()) << "Host exited before reading stdio";
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "Host did not read stdio";
    Sleep(25);
  }
  // Let main return to the blocking read before the control event.
  Sleep(250);
  EXPECT_TRUE(StopHost(CTRL_BREAK_EVENT));
}

TEST_F(HostProcessTest, CtrlCUnblocksStdioWriteAndFlushesPendingLearning) {
  CheckBlockedStdioWrite(CTRL_C_EVENT);
}

TEST_F(HostProcessTest, CtrlBreakUnblocksStdioWriteAndFlushesPendingLearning) {
  CheckBlockedStdioWrite(CTRL_BREAK_EVENT);
}

TEST_F(HostProcessTest, BrokenStdoutFlushesPendingLearning) {
  CheckBlockedStdioWrite(std::nullopt);
}

TEST_F(HostProcessTest, CtrlCUnblocksStderrAndFlushesPendingLearning) {
  CheckBlockedStderr(CTRL_C_EVENT);
}

TEST_F(HostProcessTest, CtrlBreakUnblocksStderrAndFlushesPendingLearning) {
  CheckBlockedStderr(CTRL_BREAK_EVENT);
}

TEST_F(HostProcessTest, CtrlBreakUnblocksStderrWhenShutdownLearningSaveFails) {
  CheckBlockedStderr(CTRL_BREAK_EVENT, true);
}

TEST_F(HostProcessTest, CtrlCUnblocksStderrWhenShutdownLearningSaveFails) {
  CheckBlockedStderr(CTRL_C_EVENT, true);
}

TEST_F(HostProcessTest, CtrlCUnblocksModelDiagnosticsAndFlushesPendingLearning) {
  CheckBlockedStderr(CTRL_C_EVENT, false, true);
}

TEST_F(HostProcessTest, CtrlBreakUnblocksModelDiagnosticsAndFlushesPendingLearning) {
  CheckBlockedStderr(CTRL_BREAK_EVENT, false, true);
}

}  // namespace
