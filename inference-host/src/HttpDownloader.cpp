#include "azookey/host/HttpDownloader.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <limits>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "azookey/host/HttpSession.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Windows crypto and WinHTTP headers require the base Windows declarations first.
// clang-format off
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
// clang-format on
#endif

namespace azookey::host {

static_assert(sizeof(HttpDownloadStatus) == sizeof(uint8_t));

namespace {

HttpDownloadResult Failure(std::string message, uint64_t bytes_received = 0) {
  HttpDownloadResult result;
  result.error = std::move(message);
  result.bytes_received = bytes_received;
  return result;
}

#ifdef _WIN32

constexpr DWORD kHttpStatusRangeNotSatisfiable = 416;

bool CheckCancelled(const std::function<bool()>& cancelled, std::string* error) {
  if (!cancelled || !cancelled()) return false;
  *error = "HTTP request cancelled";
  return true;
}

constexpr const char* kNetworkDisabled = "network disabled by privacy mode";

bool NetworkDisabled(const std::function<bool()>& network_allowed) {
  return network_allowed && !network_allowed();
}

// A request already on the network stops at the next check once it is no longer allowed.
std::function<bool()> WithNetworkPolicy(const std::function<bool()>& cancelled,
                                        const std::function<bool()>& network_allowed) {
  if (!network_allowed) return cancelled;
  return [cancelled, network_allowed] { return (cancelled && cancelled()) || !network_allowed(); };
}

std::string WindowsError(std::string_view operation, DWORD error = GetLastError()) {
  return std::string(operation) + " failed (Windows error " + std::to_string(error) + ")";
}

template <typename T, auto Close>
class UniqueHandle {
 public:
  UniqueHandle() = default;
  explicit UniqueHandle(T value) : value_(value) {}
  ~UniqueHandle() { reset(); }

  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;
  UniqueHandle(UniqueHandle&& other) noexcept : value_(other.release()) {}
  UniqueHandle& operator=(UniqueHandle&& other) noexcept {
    if (this != &other) reset(other.release());
    return *this;
  }

  explicit operator bool() const { return value_ != nullptr && value_ != INVALID_HANDLE_VALUE; }
  T get() const { return value_; }
  T release() {
    T value = value_;
    value_ = nullptr;
    return value;
  }
  void reset(T value = nullptr) {
    if (*this) Close(value_);
    value_ = value;
  }

 private:
  T value_{nullptr};
};

using UniqueInternetHandle = UniqueHandle<HINTERNET, WinHttpCloseHandle>;

void CloseKernelHandle(HANDLE handle) { CloseHandle(handle); }
using UniqueFileHandle = UniqueHandle<HANDLE, CloseKernelHandle>;

void CloseAlgorithm(BCRYPT_ALG_HANDLE handle) { BCryptCloseAlgorithmProvider(handle, 0); }
using UniqueAlgorithmHandle = UniqueHandle<BCRYPT_ALG_HANDLE, CloseAlgorithm>;

void CloseHash(BCRYPT_HASH_HANDLE handle) { BCryptDestroyHash(handle); }
using UniqueHashHandle = UniqueHandle<BCRYPT_HASH_HANDLE, CloseHash>;

bool IsValidSha256(std::string_view value) {
  return value.size() == 64 && std::all_of(value.begin(), value.end(),
                                           [](unsigned char ch) { return std::isxdigit(ch); });
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

std::optional<std::string> Sha256File(const std::filesystem::path& path, std::string* error,
                                      const std::function<bool()>& cancelled = {}) {
  if (CheckCancelled(cancelled, error)) return std::nullopt;
  UniqueFileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file) {
    *error = WindowsError("opening file for SHA256");
    return std::nullopt;
  }

  BCRYPT_ALG_HANDLE algorithm_raw = nullptr;
  NTSTATUS status =
      BCryptOpenAlgorithmProvider(&algorithm_raw, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
  if (status < 0) {
    *error = "opening SHA256 provider failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  UniqueAlgorithmHandle algorithm(algorithm_raw);

  DWORD object_size = 0;
  DWORD copied = 0;
  status =
      BCryptGetProperty(algorithm.get(), BCRYPT_OBJECT_LENGTH,
                        reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &copied, 0);
  if (status < 0) {
    *error = "querying SHA256 object length failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  std::vector<UCHAR> object(object_size);
  BCRYPT_HASH_HANDLE hash_raw = nullptr;
  status = BCryptCreateHash(algorithm.get(), &hash_raw, object.data(), object_size, nullptr, 0, 0);
  if (status < 0) {
    *error = "creating SHA256 hash failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  UniqueHashHandle hash(hash_raw);

  std::array<UCHAR, 65'536> buffer{};
  for (;;) {
    if (CheckCancelled(cancelled, error)) return std::nullopt;
    DWORD read = 0;
    if (!ReadFile(file.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
      *error = WindowsError("reading file for SHA256");
      return std::nullopt;
    }
    if (read == 0) break;
    status = BCryptHashData(hash.get(), buffer.data(), read, 0);
    if (status < 0) {
      *error = "updating SHA256 hash failed (NTSTATUS " + std::to_string(status) + ")";
      return std::nullopt;
    }
  }

  std::array<UCHAR, 32> digest{};
  status = BCryptFinishHash(hash.get(), digest.data(), static_cast<ULONG>(digest.size()), 0);
  if (status < 0) {
    *error = "finishing SHA256 hash failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }

  constexpr std::string_view kHex = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(digest.size() * std::size_t{2});
  for (const auto byte : digest) {
    encoded.push_back(kHex.at(byte >> 4));
    encoded.push_back(kHex.at(byte & 0x0f));
  }
  return encoded;
}

bool FileMatches(const std::filesystem::path& path, std::string_view expected, std::string* error,
                 const std::function<bool()>& cancelled = {}) {
  auto actual = Sha256File(path, error, cancelled);
  return actual && *actual == expected;
}

std::optional<uint64_t> RegularFileSize(const std::filesystem::path& path, std::string* error) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (!exists && (!ec || ec == std::errc::no_such_file_or_directory)) return uint64_t{0};
  if (ec) {
    *error = "probing file failed: " + ec.message();
    return std::nullopt;
  }
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    *error = "download path is not a regular file";
    return std::nullopt;
  }
  const auto size = std::filesystem::file_size(path, ec);
  if (ec) {
    *error = "reading download file size failed: " + ec.message();
    return std::nullopt;
  }
  return static_cast<uint64_t>(size);
}

struct ParsedUrl {
  std::wstring host;
  std::wstring path;
  INTERNET_PORT port{};
  bool secure{false};
  bool loopback{false};
};

std::optional<ParsedUrl> ParseUrl(const std::wstring& url, std::string* error) {
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  components.dwHostNameLength = static_cast<DWORD>(-1);
  components.dwUrlPathLength = static_cast<DWORD>(-1);
  components.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &components)) {
    *error = WindowsError("parsing download URL");
    return std::nullopt;
  }
  if (components.nScheme != INTERNET_SCHEME_HTTP && components.nScheme != INTERNET_SCHEME_HTTPS) {
    *error = "download URL must use HTTP or HTTPS";
    return std::nullopt;
  }
  if (components.dwHostNameLength == 0) {
    *error = "download URL has no host";
    return std::nullopt;
  }

  ParsedUrl parsed;
  parsed.host.assign(components.lpszHostName, components.dwHostNameLength);
  std::wstring normalized_host = parsed.host;
  std::transform(normalized_host.begin(), normalized_host.end(), normalized_host.begin(),
                 [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
  parsed.loopback = normalized_host == L"localhost" || normalized_host == L"127.0.0.1" ||
                    normalized_host == L"::1" || normalized_host == L"[::1]";
  if (components.nScheme == INTERNET_SCHEME_HTTP && !parsed.loopback) {
    *error = "cleartext HTTP downloads are only allowed for loopback tests";
    return std::nullopt;
  }
  if (components.dwUrlPathLength > 0) {
    parsed.path.assign(components.lpszUrlPath, components.dwUrlPathLength);
  } else {
    parsed.path = L"/";
  }
  if (components.dwExtraInfoLength > 0) {
    parsed.path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
  }
  parsed.port = components.nPort;
  parsed.secure = components.nScheme == INTERNET_SCHEME_HTTPS;
  return parsed;
}

std::optional<DWORD> QueryStatusCode(HINTERNET request, std::string* error) {
  DWORD status = 0;
  DWORD size = sizeof(status);
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
    *error = WindowsError("reading HTTP status");
    return std::nullopt;
  }
  return status;
}

std::optional<std::wstring> QueryHeader(HINTERNET request, DWORD query) {
  DWORD size = 0;
  if (WinHttpQueryHeaders(request, query, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER,
                          &size, WINHTTP_NO_HEADER_INDEX) ||
      GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
    return std::nullopt;
  }
  std::wstring value(size / sizeof(wchar_t), L'\0');
  if (!WinHttpQueryHeaders(request, query, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &size,
                           WINHTTP_NO_HEADER_INDEX)) {
    return std::nullopt;
  }
  value.resize(size / sizeof(wchar_t));
  while (!value.empty() && value.back() == L'\0') value.pop_back();
  return value;
}

bool ContentRangeStartsAt(std::wstring_view value, uint64_t expected) {
  constexpr std::wstring_view kPrefix = L"bytes ";
  if (!value.starts_with(kPrefix)) return false;
  value.remove_prefix(kPrefix.size());
  const auto dash = value.find(L'-');
  if (dash == std::wstring_view::npos || dash == 0) return false;
  uint64_t start = 0;
  for (const auto ch : value.substr(0, dash)) {
    if (ch < L'0' || ch > L'9') return false;
    const auto digit = static_cast<uint64_t>(ch - L'0');
    if (start > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
    start = start * 10 + digit;
  }
  return start == expected;
}

UniqueFileHandle OpenPartFile(const std::filesystem::path& path, bool append, std::string* error) {
  UniqueFileHandle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                    append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                    nullptr));
  if (!file) {
    *error = WindowsError("opening partial download");
    return {};
  }
  if (append) {
    LARGE_INTEGER end{};
    end.QuadPart = 0;
    if (!SetFilePointerEx(file.get(), end, nullptr, FILE_END)) {
      *error = WindowsError("seeking partial download");
      return {};
    }
  }
  return file;
}

// An asynchronous WinHTTP request (the session is opened with WINHTTP_FLAG_ASYNC), so that a
// cancellation can stop a wait for the connection, the headers or the body (DEV-1842).
// WinHttpCloseHandle must not be used to abort a synchronous request from another thread.
// Only the calling thread calls WinHTTP on the request handle and runs `cancelled`; the status
// callback only publishes completion state. The handle is closed by the calling thread, and the
// callback state and the read buffer stay alive until HANDLE_CLOSING, the last callback.
class AsyncRequest {
 public:
  AsyncRequest() = default;
  ~AsyncRequest() { Close(); }
  AsyncRequest(const AsyncRequest&) = delete;
  AsyncRequest& operator=(const AsyncRequest&) = delete;

  // Takes ownership of request, also on failure.
  bool Attach(HINTERNET request, std::string* error) {
    request_ = request;
    if (!request_) {
      *error = WindowsError("opening HTTP request");
      return false;
    }
    auto context = reinterpret_cast<DWORD_PTR>(this);
    if (!WinHttpSetOption(request_, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) {
      *error = WindowsError("setting HTTP request context");
      return false;
    }
    if (WinHttpSetStatusCallback(
            request_, Callback,
            WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
            0) == WINHTTP_INVALID_STATUS_CALLBACK) {
      *error = WindowsError("registering HTTP request callback");
      return false;
    }
    callback_registered_ = true;
    return true;
  }

  HINTERNET get() const { return request_; }
  const unsigned char* buffer() const { return buffer_.data(); }
  DWORD buffer_size() const { return static_cast<DWORD>(buffer_.size()); }

  // Sends the GET and waits for the response headers, connecting first if needed.
  bool SendAndReceive(const std::function<bool()>& cancelled, std::string* error) {
    if (CheckCancelled(cancelled, error)) return false;
    Begin();
    if (!WinHttpSendRequest(request_, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0,
                            0, reinterpret_cast<DWORD_PTR>(this))) {
      *error = WindowsError("sending HTTP request");
      return false;
    }
    if (!Wait(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, "sending HTTP request", cancelled,
              error)) {
      return false;
    }
    Begin();
    if (!WinHttpReceiveResponse(request_, nullptr)) {
      *error = WindowsError("receiving HTTP response");
      return false;
    }
    return Wait(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, "receiving HTTP response", cancelled,
                error);
  }

  bool QueryDataAvailable(const std::function<bool()>& cancelled, DWORD* available,
                          std::string* error) {
    Begin();
    if (!WinHttpQueryDataAvailable(request_, nullptr)) {
      *error = WindowsError("querying HTTP response data");
      return false;
    }
    if (!Wait(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, "querying HTTP response data", cancelled,
              error)) {
      return false;
    }
    *available = bytes_;
    return true;
  }

  // Reads into buffer().
  bool Read(DWORD requested, const std::function<bool()>& cancelled, DWORD* read,
            std::string* error) {
    Begin();
    if (!WinHttpReadData(request_, buffer_.data(), std::min(requested, buffer_size()), nullptr)) {
      *error = WindowsError("reading HTTP response");
      return false;
    }
    if (!Wait(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, "reading HTTP response", cancelled, error)) {
      return false;
    }
    *read = bytes_;
    return true;
  }

 private:
  static void CALLBACK Callback(HINTERNET, DWORD_PTR context, DWORD status, void* data,
                                DWORD size) {
    if (!context) return;
    auto& self = *reinterpret_cast<AsyncRequest*>(context);
    const std::lock_guard lock(self.mutex_);
    switch (status) {
      case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        self.closed_ = true;
        break;
      case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        const auto error = static_cast<const WINHTTP_ASYNC_RESULT*>(data)->dwError;
        // A zero error code must still end the wait as a failure.
        self.failure_ = error == 0 ? ERROR_WINHTTP_INTERNAL_ERROR : error;
        break;
      }
      case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
        self.completion_ = status;
        self.bytes_ = *static_cast<const DWORD*>(data);
        break;
      case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
      case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
      case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        self.completion_ = status;
        self.bytes_ = size;
        break;
      default:
        return;
    }
    // Notify under the lock: once HANDLE_CLOSING is seen the waiter may destroy this object
    // as soon as the lock is released.
    self.changed_.notify_all();
  }

  void Begin() {
    const std::lock_guard lock(mutex_);
    completion_ = 0;
    bytes_ = 0;
  }

  // Waits on the calling thread for one asynchronous operation. A cancellation observed here
  // wins over a completion that arrives at the same time; the handle is then closed by Close().
  bool Wait(DWORD expected, std::string_view operation, const std::function<bool()>& cancelled,
            std::string* error) {
    for (;;) {
      if (CheckCancelled(cancelled, error)) return false;
      std::unique_lock lock(mutex_);
      if (failure_ != 0) {
        *error = WindowsError(operation, failure_);
        return false;
      }
      if (completion_ == expected) return true;
      changed_.wait_for(lock, kCancellationPollInterval,
                        [&] { return failure_ != 0 || completion_ == expected; });
    }
  }

  void Close() {
    if (!request_) return;
    const bool closed = WinHttpCloseHandle(request_) != FALSE;
    request_ = nullptr;
    // A failed close sends no HANDLE_CLOSING, so waiting for it would never end.
    if (!closed || !callback_registered_) return;
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return closed_; });
  }

  static constexpr std::chrono::milliseconds kCancellationPollInterval{20};

  HINTERNET request_{nullptr};
  bool callback_registered_{false};
  std::mutex mutex_;
  std::condition_variable changed_;
  DWORD completion_{0};
  DWORD bytes_{0};
  DWORD failure_{0};
  bool closed_{false};
  std::array<unsigned char, 65'536> buffer_{};
};

template <typename Sink>
bool ReadResponse(AsyncRequest& request, uint64_t initial_size, uint64_t max_bytes,
                  uint64_t* bytes_received, const std::function<bool()>& cancelled, Sink&& sink,
                  std::string* error) {
  for (;;) {
    if (CheckCancelled(cancelled, error)) return false;
    DWORD available = 0;
    if (!request.QueryDataAvailable(cancelled, &available, error)) return false;
    if (available == 0) break;
    while (available > 0) {
      if (CheckCancelled(cancelled, error)) return false;
      DWORD read = 0;
      if (!request.Read(available, cancelled, &read, error)) return false;
      if (CheckCancelled(cancelled, error)) return false;
      if (read == 0) {
        *error = "HTTP response ended before the advertised data was read";
        return false;
      }
      if (initial_size > max_bytes || *bytes_received > max_bytes - initial_size ||
          read > max_bytes - initial_size - *bytes_received) {
        *error = "HTTP response exceeds the configured maximum size";
        return false;
      }
      if (!sink(request.buffer(), read)) return false;
      *bytes_received += read;
      available -= read;
    }
  }
  return !CheckCancelled(cancelled, error);
}

// The full size the response announces: Content-Length, plus the resumed prefix for a 206.
// 0 when there is no usable Content-Length.
uint64_t AnnouncedTotalSize(HINTERNET request, uint64_t initial_size) {
  const auto value = QueryHeader(request, WINHTTP_QUERY_CONTENT_LENGTH);
  if (!value || value->empty()) return 0;
  uint64_t length = 0;
  for (const auto ch : *value) {
    if (ch < L'0' || ch > L'9') return 0;
    const auto digit = static_cast<uint64_t>(ch - L'0');
    if (length > (std::numeric_limits<uint64_t>::max() - digit) / 10) return 0;
    length = length * 10 + digit;
  }
  return length > std::numeric_limits<uint64_t>::max() - initial_size ? 0 : initial_size + length;
}

bool ReadResponseToFile(AsyncRequest& request, HANDLE file, uint64_t initial_size,
                        uint64_t max_bytes, uint64_t* bytes_received,
                        const std::function<bool()>& cancelled,
                        const std::function<void(uint64_t, uint64_t)>& progress,
                        std::string* error) {
  const uint64_t total = progress ? AnnouncedTotalSize(request.get(), initial_size) : 0;
  if (!ReadResponse(
          request, initial_size, max_bytes, bytes_received, cancelled,
          [&](const unsigned char* data, DWORD size) {
            DWORD written = 0;
            if (!WriteFile(file, data, size, &written, nullptr) || written != size) {
              *error = WindowsError("writing partial download");
              *bytes_received += written;
              return false;
            }
            // ReadResponse adds size to *bytes_received only after the sink returns.
            if (progress) progress(initial_size + *bytes_received + size, total);
            return true;
          },
          error)) {
    return false;
  }
  if (!FlushFileBuffers(file)) {
    *error = WindowsError("flushing partial download");
    return false;
  }
  return true;
}

bool PromotePartFile(const std::filesystem::path& part, const std::filesystem::path& destination,
                     std::string* error) {
  if (!MoveFileExW(part.c_str(), destination.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    *error = WindowsError("promoting verified download");
    return false;
  }
  return true;
}

#endif

}  // namespace

std::optional<std::string> ComputeFileSha256(const std::filesystem::path& path,
                                             std::string* error) {
  std::string ignored;
  std::string& sink = error ? *error : ignored;
#ifdef _WIN32
  return Sha256File(path, &sink);
#else
  (void)path;
  sink = "SHA256 is only supported on Windows";
  return std::nullopt;
#endif
}

std::optional<std::string> ComputeSha256(std::string_view bytes, std::string* error) {
  std::string ignored;
  std::string& sink = error ? *error : ignored;
#ifdef _WIN32
  BCRYPT_ALG_HANDLE algorithm_raw = nullptr;
  NTSTATUS status =
      BCryptOpenAlgorithmProvider(&algorithm_raw, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
  if (status < 0) {
    sink = "opening SHA256 provider failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  UniqueAlgorithmHandle algorithm(algorithm_raw);

  DWORD object_size = 0;
  DWORD copied = 0;
  status =
      BCryptGetProperty(algorithm.get(), BCRYPT_OBJECT_LENGTH,
                        reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &copied, 0);
  if (status < 0) {
    sink = "querying SHA256 object length failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  std::vector<UCHAR> object(object_size);
  BCRYPT_HASH_HANDLE hash_raw = nullptr;
  status = BCryptCreateHash(algorithm.get(), &hash_raw, object.data(), object_size, nullptr, 0, 0);
  if (status < 0) {
    sink = "creating SHA256 hash failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  UniqueHashHandle hash(hash_raw);

  while (!bytes.empty()) {
    // Bound each update before narrowing size_t to CNG's ULONG byte count.
    const auto chunk_size = std::min(bytes.size(), std::size_t{65'536});
    status = BCryptHashData(hash.get(), reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                            static_cast<ULONG>(chunk_size), 0);
    if (status < 0) {
      sink = "updating SHA256 hash failed (NTSTATUS " + std::to_string(status) + ")";
      return std::nullopt;
    }
    bytes.remove_prefix(chunk_size);
  }

  std::array<UCHAR, 32> digest{};
  status = BCryptFinishHash(hash.get(), digest.data(), static_cast<ULONG>(digest.size()), 0);
  if (status < 0) {
    sink = "finishing SHA256 hash failed (NTSTATUS " + std::to_string(status) + ")";
    return std::nullopt;
  }
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(digest.size() * std::size_t{2});
  for (const auto byte : digest) {
    encoded.push_back(kHex.at(byte >> 4));
    encoded.push_back(kHex.at(byte & 0x0f));
  }
  return encoded;
#else
  (void)bytes;
  sink = "SHA256 is only supported on Windows";
  return std::nullopt;
#endif
}

HttpDownloader::HttpDownloader(std::wstring user_agent) : user_agent_(std::move(user_agent)) {}

HttpDownloadResult HttpDownloader::Download(const HttpDownloadRequest& request) const {
#ifndef _WIN32
  (void)request;
  return Failure("HTTP downloads are only supported on Windows");
#else
  if (request.url.empty() || request.destination.empty() || request.max_bytes == 0 ||
      !IsValidSha256(request.expected_sha256)) {
    return Failure(
        "download request requires an HTTP URL, destination, 64-character SHA256, and max_bytes");
  }
  const auto expected = LowerAscii(request.expected_sha256);
  std::string error;
  if (CheckCancelled(request.cancelled, &error)) return Failure(std::move(error));

  std::error_code ec;
  if (std::filesystem::is_regular_file(request.destination, ec) && !ec) {
    std::string hash_error;
    if (FileMatches(request.destination, expected, &hash_error, request.cancelled)) {
      if (CheckCancelled(request.cancelled, &error)) return Failure(std::move(error));
      HttpDownloadResult result;
      result.status = HttpDownloadStatus::AlreadyValid;
      return result;
    }
  }
  if (CheckCancelled(request.cancelled, &error)) return Failure(std::move(error));
  // The local copy above is the only source privacy.mode=offline permits.
  if (NetworkDisabled(request.network_allowed)) return Failure(kNetworkDisabled);
  const auto cancelled = WithNetworkPolicy(request.cancelled, request.network_allowed);

  const auto parent = request.destination.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) return Failure("creating download directory failed: " + ec.message());
  }
  auto part = request.destination;
  part += L".part";

  auto parsed = ParseUrl(request.url, &error);
  if (!parsed) return Failure(std::move(error));
  if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));

  UniqueInternetHandle session(OpenHttpSession(
      user_agent_.c_str(), parsed->loopback, true, static_cast<int>(request.connect_timeout_ms),
      static_cast<int>(request.send_timeout_ms), static_cast<int>(request.receive_timeout_ms)));
  if (!session) return Failure(WindowsError("opening WinHTTP session"));
  if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));

  UniqueInternetHandle connection(
      WinHttpConnect(session.get(), parsed->host.c_str(), parsed->port, 0));
  if (!connection) return Failure(WindowsError("opening WinHTTP connection"));

  for (int attempt = 0; attempt < 2; ++attempt) {
    if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));
    auto part_size = RegularFileSize(part, &error);
    if (!part_size) return Failure(std::move(error));
    if (*part_size > request.max_bytes) {
      return Failure("partial download exceeds the configured maximum size");
    }
    const uint64_t resume_offset = attempt == 0 ? *part_size : 0;

    // Declared after the connection, so it is closed (and HANDLE_CLOSING awaited) first.
    AsyncRequest http_request;
    if (!http_request.Attach(
            WinHttpOpenRequest(connection.get(), L"GET", parsed->path.c_str(), nullptr,
                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               parsed->secure ? WINHTTP_FLAG_SECURE : 0),
            &error)) {
      return Failure(std::move(error));
    }
    if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));

    if (resume_offset > 0) {
      const auto range = L"Range: bytes=" + std::to_wstring(resume_offset) + L"-";
      if (!WinHttpAddRequestHeaders(http_request.get(), range.c_str(),
                                    static_cast<DWORD>(range.size()),
                                    WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
        return Failure(WindowsError("adding HTTP Range header"));
      }
    }
    if (!http_request.SendAndReceive(cancelled, &error)) return Failure(std::move(error));
    if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));

    auto status = QueryStatusCode(http_request.get(), &error);
    if (!status) return Failure(std::move(error));

    if (*status == kHttpStatusRangeNotSatisfiable && resume_offset > 0) {
      std::string hash_error;
      if (FileMatches(part, expected, &hash_error, cancelled)) {
        if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));
        if (!PromotePartFile(part, request.destination, &error)) return Failure(std::move(error));
        HttpDownloadResult result;
        result.status = HttpDownloadStatus::Downloaded;
        result.resumed = true;
        return result;
      }
      if (attempt == 0) continue;
    }

    const bool partial = *status == HTTP_STATUS_PARTIAL_CONTENT;
    if (*status != HTTP_STATUS_OK && !partial) {
      return Failure("HTTP download failed with status " + std::to_string(*status));
    }
    if (partial) {
      const auto content_range = QueryHeader(http_request.get(), WINHTTP_QUERY_CONTENT_RANGE);
      if (resume_offset == 0 || !content_range ||
          !ContentRangeStartsAt(*content_range, resume_offset)) {
        return Failure("HTTP partial response has an invalid Content-Range");
      }
    }

    HttpDownloadResult result;
    result.resumed = partial;
    if (CheckCancelled(cancelled, &error)) return Failure(std::move(error));
    auto file = OpenPartFile(part, partial, &error);
    if (!file) return Failure(std::move(error));
    const uint64_t initial_size = partial ? resume_offset : 0;
    if (!ReadResponseToFile(http_request, file.get(), initial_size, request.max_bytes,
                            &result.bytes_received, cancelled, request.progress, &error)) {
      return Failure(std::move(error), result.bytes_received);
    }
    file.reset();

    std::string hash_error;
    if (!FileMatches(part, expected, &hash_error, cancelled)) {
      return Failure(hash_error.empty() ? "downloaded file SHA256 does not match expected value"
                                        : std::move(hash_error),
                     result.bytes_received);
    }
    if (CheckCancelled(cancelled, &error)) {
      return Failure(std::move(error), result.bytes_received);
    }
    if (!PromotePartFile(part, request.destination, &error)) {
      return Failure(std::move(error), result.bytes_received);
    }
    result.status = HttpDownloadStatus::Downloaded;
    return result;
  }

  return Failure("HTTP resume could not be restarted");
#endif
}

HttpTextResult HttpDownloader::FetchText(const HttpTextRequest& request) const {
#ifndef _WIN32
  (void)request;
  return {{}, "HTTP downloads are only supported on Windows"};
#else
  if (request.url.empty() || request.max_bytes == 0) {
    return {{}, "text request requires an HTTP URL and max_bytes"};
  }
  std::string error;
  if (CheckCancelled(request.cancelled, &error)) return {{}, std::move(error)};
  if (NetworkDisabled(request.network_allowed)) return {{}, kNetworkDisabled};
  const auto cancelled = WithNetworkPolicy(request.cancelled, request.network_allowed);
  auto parsed = ParseUrl(request.url, &error);
  if (!parsed) return {{}, std::move(error)};
  if (CheckCancelled(cancelled, &error)) return {{}, std::move(error)};

  UniqueInternetHandle session(OpenHttpSession(
      user_agent_.c_str(), parsed->loopback, true, static_cast<int>(request.connect_timeout_ms),
      static_cast<int>(request.send_timeout_ms), static_cast<int>(request.receive_timeout_ms)));
  if (!session) return {{}, WindowsError("opening WinHTTP session")};
  if (CheckCancelled(cancelled, &error)) return {{}, std::move(error)};
  UniqueInternetHandle connection(
      WinHttpConnect(session.get(), parsed->host.c_str(), parsed->port, 0));
  if (!connection) return {{}, WindowsError("opening WinHTTP connection")};
  if (CheckCancelled(cancelled, &error)) return {{}, std::move(error)};
  AsyncRequest http_request;
  if (!http_request.Attach(
          WinHttpOpenRequest(connection.get(), L"GET", parsed->path.c_str(), nullptr,
                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                             parsed->secure ? WINHTTP_FLAG_SECURE : 0),
          &error)) {
    return {{}, std::move(error)};
  }
  if (!http_request.SendAndReceive(cancelled, &error)) return {{}, std::move(error)};
  if (CheckCancelled(cancelled, &error)) return {{}, std::move(error)};
  const auto status = QueryStatusCode(http_request.get(), &error);
  if (!status) return {{}, std::move(error)};
  if (*status != HTTP_STATUS_OK) {
    return {{}, "HTTP text request failed with status " + std::to_string(*status)};
  }

  HttpTextResult result;
  uint64_t received = 0;
  if (!ReadResponse(
          http_request, 0, request.max_bytes, &received, cancelled,
          [&](const unsigned char* data, DWORD size) {
            result.body.append(reinterpret_cast<const char*>(data), size);
            return true;
          },
          &error)) {
    return {{}, std::move(error)};
  }
  return result;
#endif
}

}  // namespace azookey::host
