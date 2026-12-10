#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <gtest/gtest.h>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "azookey/host/AiBackend.h"
#include "azookey/host/HttpDownloader.h"
#include "azookey/host/TrendingWordFetcher.h"
#include "azookey/host/UpdateChecker.h"
#include "azookey/logging/RuntimeLogger.h"

namespace {

constexpr char kFixtureBytes[] = {'G', 'G', 'U', 'F', '\x03', '\0', '\0', '\0', 'f', 'i', 'x',
                                  't', 'u', 'r', 'e', '-',    'm',  'o',  'd',  'e', 'l'};
constexpr std::string_view kFixture(kFixtureBytes, sizeof(kFixtureBytes));
constexpr std::string_view kFixtureSha256 =
    "cce8fa5c83c8d9494aec0ed9c4ec59739e15c6352216e2f4377b3d8194e48082";

TEST(HttpDownloaderTest, ComputeSha256MatchesKnownVectors) {
  std::string error;
  const auto empty = azookey::host::ComputeSha256({}, &error);
  ASSERT_TRUE(empty) << error;
  EXPECT_EQ(*empty, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  const auto abc = azookey::host::ComputeSha256("abc", nullptr);
  ASSERT_TRUE(abc);
  EXPECT_EQ(*abc, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(HttpDownloaderTest, ComputeSha256IncludesEmbeddedNullBytes) {
  std::string error;
  const auto hash = azookey::host::ComputeSha256(kFixture, &error);
  ASSERT_TRUE(hash) << error;
  EXPECT_EQ(*hash, kFixtureSha256);
}

TEST(HttpDownloaderTest, ComputeSha256HashesAcrossMultipleChunks) {
  std::string error;
  const auto hash = azookey::host::ComputeSha256(std::string(1'000'000, 'a'), &error);
  ASSERT_TRUE(hash) << error;
  EXPECT_EQ(*hash, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

class WinsockScope {
 public:
  WinsockScope() {
    WSADATA data{};
    ok_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }
  ~WinsockScope() {
    if (ok_) WSACleanup();
  }
  bool ok() const { return ok_; }

 private:
  bool ok_{false};
};

class TempDirectory {
 public:
  TempDirectory() {
    static std::atomic<uint64_t> next_id{0};
    path_ = std::filesystem::temp_directory_path() /
            ("azookey-http-downloader-" + std::to_string(GetCurrentProcessId()) + "-" +
             std::to_string(next_id.fetch_add(1)));
    std::filesystem::create_directories(path_);
  }
  ~TempDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

bool SendAll(SOCKET socket, std::string_view data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const int chunk = send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
    if (chunk <= 0) return false;
    sent += static_cast<size_t>(chunk);
  }
  return true;
}

class LocalHttpServer {
 public:
  LocalHttpServer(std::string body, bool honor_range, size_t request_count = 1,
                  unsigned delay_ms = 0, unsigned status = 200,
                  std::map<std::string, std::string> path_bodies = {})
      : body_(std::move(body)),
        path_bodies_(std::move(path_bodies)),
        honor_range_(honor_range),
        request_count_(request_count),
        delay_ms_(delay_ms),
        status_(status) {
    socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET) return;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
            SOCKET_ERROR ||
        listen(socket_, static_cast<int>(request_count_)) == SOCKET_ERROR) {
      closesocket(socket_);
      socket_ = INVALID_SOCKET;
      return;
    }

    int length = sizeof(address);
    if (getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR) {
      closesocket(socket_);
      socket_ = INVALID_SOCKET;
      return;
    }
    port_ = ntohs(address.sin_port);
    worker_ = std::thread([this, listener = socket_] { Serve(listener); });
  }

  ~LocalHttpServer() {
    if (socket_ != INVALID_SOCKET) {
      shutdown(socket_, SD_BOTH);
      closesocket(socket_);
      socket_ = INVALID_SOCKET;
    }
    Wait();
  }

  bool ok() const { return socket_ != INVALID_SOCKET; }
  std::wstring url(std::wstring_view path = L"/model.gguf") const {
    return L"http://127.0.0.1:" + std::to_wstring(port_) + std::wstring(path);
  }
  void Wait() {
    if (worker_.joinable()) worker_.join();
  }
  std::string request(size_t index = 0) const {
    std::lock_guard lock(mutex_);
    return index < requests_.size() ? requests_[index] : std::string{};
  }

 private:
  void Serve(SOCKET listener) {
    for (size_t index = 0; index < request_count_; ++index) {
      if (!ServeOne(listener)) break;
    }
  }

  bool ServeOne(SOCKET listener) {
    const SOCKET client = accept(listener, nullptr, nullptr);
    if (client == INVALID_SOCKET) return false;
    // A failed test may stop before sending every header or reading the body.
    // Bound accepted sockets too; closing the listener only releases accept().
    const DWORD timeout_ms = 5000;
    if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                   sizeof(timeout_ms)) == SOCKET_ERROR ||
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                   sizeof(timeout_ms)) == SOCKET_ERROR) {
      closesocket(client);
      return false;
    }

    std::string request;
    char buffer[1024];
    while (request.find("\r\n\r\n") == std::string::npos) {
      const int read = recv(client, buffer, sizeof(buffer), 0);
      if (read <= 0) break;
      request.append(buffer, static_cast<size_t>(read));
    }
    const auto body_start = request.find("\r\n\r\n");
    const auto length_header = request.find("Content-Length: ");
    if (body_start != std::string::npos && length_header != std::string::npos) {
      const auto body_length = std::stoul(request.substr(length_header + 16));
      while (request.size() < body_start + 4 + body_length) {
        const int count = recv(client, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        request.append(buffer, static_cast<size_t>(count));
      }
    }
    {
      std::lock_guard lock(mutex_);
      requests_.push_back(request);
    }
    if (delay_ms_) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));

    std::string_view body = body_;
    unsigned status = status_;
    if (!path_bodies_.empty()) {
      const auto path_begin = request.find(' ');
      const auto path_end = request.find(' ', path_begin == std::string::npos ? 0 : path_begin + 1);
      const auto found =
          path_begin == std::string::npos || path_end == std::string::npos
              ? path_bodies_.end()
              : path_bodies_.find(request.substr(path_begin + 1, path_end - path_begin - 1));
      if (found == path_bodies_.end()) {
        status = 404;
        body = {};
      } else {
        body = found->second;
      }
    }
    size_t offset = 0;
    bool partial = false;
    bool range_not_satisfiable = false;
    constexpr std::string_view kRange = "Range: bytes=";
    const auto range = request.find(kRange);
    if (honor_range_ && range != std::string::npos) {
      const auto begin = range + kRange.size();
      const auto end = request.find('-', begin);
      if (end != std::string::npos) {
        try {
          offset = std::stoull(request.substr(begin, end - begin));
          partial = offset < body.size();
          range_not_satisfiable = offset >= body.size();
        } catch (...) {
          offset = 0;
        }
      }
    }

    const std::string_view payload =
        range_not_satisfiable ? std::string_view{} : body.substr(partial ? offset : 0);
    std::string response = range_not_satisfiable ? "HTTP/1.1 416 Range Not Satisfiable\r\n"
                                                 : (partial ? "HTTP/1.1 206 Partial Content\r\n"
                                                            : "HTTP/1.1 200 OK\r\n");
    if (status != 200) response = "HTTP/1.1 " + std::to_string(status) + " Error\r\n";
    if (partial) {
      response += "Content-Range: bytes " + std::to_string(offset) + "-" +
                  std::to_string(body.size() - 1) + "/" + std::to_string(body.size()) + "\r\n";
    } else if (range_not_satisfiable) {
      response += "Content-Range: bytes */" + std::to_string(body.size()) + "\r\n";
    }
    response +=
        "Content-Length: " + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n";
    response.append(payload);
    SendAll(client, response);
    shutdown(client, SD_BOTH);
    closesocket(client);
    return true;
  }

  std::string body_;
  const std::map<std::string, std::string> path_bodies_;
  bool honor_range_{false};
  size_t request_count_{1};
  unsigned delay_ms_{0};
  unsigned status_{200};
  SOCKET socket_{INVALID_SOCKET};
  uint16_t port_{0};
  std::thread worker_;
  mutable std::mutex mutex_;
  std::vector<std::string> requests_;
};

// Reads one request, sends `prefix` (nothing, or headers and part of a body), then holds the
// connection open until Release() or destruction, so the client stays waiting in WinHTTP.
class HoldingHttpServer {
 public:
  explicit HoldingHttpServer(std::string prefix) : prefix_(std::move(prefix)) {
    socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET) return;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    if (bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
            SOCKET_ERROR ||
        listen(socket_, 1) == SOCKET_ERROR ||
        getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR) {
      closesocket(socket_);
      socket_ = INVALID_SOCKET;
      return;
    }
    port_ = ntohs(address.sin_port);
    listener_open_ = true;
    worker_ = std::thread([this, listener = socket_] { Serve(listener); });
  }

  ~HoldingHttpServer() {
    Release();
    if (worker_.joinable()) worker_.join();
  }

  bool ok() const { return socket_ != INVALID_SOCKET; }
  std::wstring url() const {
    return L"http://127.0.0.1:" + std::to_wstring(port_) + L"/model.gguf";
  }
  bool holding() const {
    std::lock_guard lock(mutex_);
    return holding_;
  }
  // Also closes the listener, so a client that reconnects after the release is refused
  // instead of waiting in the backlog.
  void Release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    changed_.notify_all();
    if (listener_open_) {
      listener_open_ = false;
      shutdown(socket_, SD_BOTH);
      closesocket(socket_);
    }
  }

 private:
  void Serve(SOCKET listener) {
    const SOCKET client = accept(listener, nullptr, nullptr);
    if (client == INVALID_SOCKET) return;
    const DWORD timeout_ms = 5000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
               sizeof(timeout_ms));
    std::string request;
    char buffer[1024];
    while (request.find("\r\n\r\n") == std::string::npos) {
      const int read = recv(client, buffer, sizeof(buffer), 0);
      if (read <= 0) break;
      request.append(buffer, static_cast<size_t>(read));
    }
    SendAll(client, prefix_);
    std::unique_lock lock(mutex_);
    holding_ = true;
    changed_.wait(lock, [this] { return released_; });
    lock.unlock();
    shutdown(client, SD_BOTH);
    closesocket(client);
  }

  const std::string prefix_;
  SOCKET socket_{INVALID_SOCKET};
  uint16_t port_{0};
  std::thread worker_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  bool holding_{false};
  bool released_{false};
  bool listener_open_{false};
};

// A cancellation that turns true only after the client has asked it kArmedPolls times since
// `armed` became true. Checks between WinHTTP calls alone never reach that count while the
// client is blocked in one; only a wait that keeps polling the cancellation does.
class PolledCancellation {
 public:
  static constexpr int kArmedPolls = 20;

  explicit PolledCancellation(std::function<bool()> armed) : armed_(std::move(armed)) {}

  std::function<bool()> callback() {
    return [this] {
      const auto id = std::this_thread::get_id();
      if (!caller_) caller_ = id;
      if (*caller_ != id) called_from_another_thread_ = true;
      if (!armed_()) return false;
      return ++armed_polls_ > kArmedPolls;
    };
  }
  bool called_from_another_thread() const { return called_from_another_thread_; }

 private:
  std::function<bool()> armed_;
  std::optional<std::thread::id> caller_;
  int armed_polls_{0};
  bool called_from_another_thread_{false};
};

// Runs call() on a worker and waits up to a bound far above a cancellation's latency, including
// under coverage. The bound is not the measure; a request that ignored the cancellation would
// otherwise wait for its 10-minute receive timeout. Afterwards the server is released so that
// such a request ends and the worker can be joined. nullopt when the bound passed.
template <typename Result, typename Call>
std::optional<Result> RunBounded(HoldingHttpServer& server, Call call) {
  std::promise<Result> done;
  auto future = done.get_future();
  std::thread worker([&] { done.set_value(call()); });
  const bool finished = future.wait_for(std::chrono::seconds(30)) == std::future_status::ready;
  server.Release();
  worker.join();
  if (!finished) return std::nullopt;
  return future.get();
}

constexpr uint32_t kLongReceiveTimeoutMs = 10 * 60 * 1000;

void WriteFile(const std::filesystem::path& path, std::string_view contents) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

azookey::host::HttpDownloadRequest Request(std::wstring url,
                                           const std::filesystem::path& destination,
                                           std::string expected_sha256) {
  azookey::host::HttpDownloadRequest request;
  request.url = std::move(url);
  request.destination = destination;
  request.expected_sha256 = std::move(expected_sha256);
  request.max_bytes = kFixture.size();
  request.connect_timeout_ms = 1000;
  request.send_timeout_ms = 1000;
  request.receive_timeout_ms = 1000;
  return request;
}

constexpr std::string_view kTrendingAsset =
    R"({"version":1,"generated_at":"2026-10-09T00:00:00Z","words":[)"
    R"({"surface":"新語","reading":"しんご","rank":1}]})";

class TrendingWordHttpIntegrationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(winsock_.ok());
    ASSERT_TRUE(store_.Load());
    store_.Observe("既存語", "きぞんご", 10, 3, false);
    ASSERT_TRUE(store_.Save());
    WriteFile(cache_, "old cache");
    ASSERT_EQ(ReadFile(cache_), "old cache");
  }

  azookey::host::TrendingFetchStatus Fetch(LocalHttpServer& server) {
    azookey::host::TrendingFetchDependencies dependencies;
    dependencies.fetch_text = [this](const azookey::host::HttpTextRequest& request) {
      metadata_result_ = azookey::host::HttpDownloader().FetchText(request);
      return *metadata_result_;
    };
    dependencies.download = [this](const azookey::host::HttpDownloadRequest& request) {
      download_result_ = azookey::host::HttpDownloader().Download(request);
      return *download_result_;
    };
    dependencies.now_epoch = [] { return uint64_t{100}; };
    azookey::host::TrendingWordFetcher fetcher(store_, cache_, server.url(L"/trending-words.json"),
                                               std::move(dependencies));
    fetcher.UpdateSettings(true, 24, false);
    return fetcher.FetchOnce();
  }

  void ExpectDownloadRequestsAndCleanStaging(const LocalHttpServer& server) {
    EXPECT_TRUE(server.request(0).starts_with("GET /trending-words.json.sha256 "));
    EXPECT_TRUE(server.request(1).starts_with("GET /trending-words.json "));
    EXPECT_TRUE(server.request(0).ends_with("\r\n\r\n"));
    EXPECT_TRUE(server.request(1).ends_with("\r\n\r\n"));
    EXPECT_TRUE(server.request(2).empty());
    EXPECT_FALSE(std::filesystem::exists(cache_.wstring() + L".download"));
    EXPECT_FALSE(std::filesystem::exists(cache_.wstring() + L".download.part"));
  }

  void ExpectOldStoreAndCache(const std::string& before) {
    EXPECT_EQ(ReadFile(cache_), "old cache");
    EXPECT_EQ(store_.SerializeText(), before);
    azookey::learning::AutoWordStore reloaded(store_.path());
    ASSERT_TRUE(reloaded.Load());
    EXPECT_EQ(reloaded.SerializeText(), before);
  }

  WinsockScope winsock_;
  TempDirectory temp_;
  azookey::learning::AutoWordStore store_{temp_.path() / "auto_words.tsv"};
  const std::filesystem::path cache_{temp_.path() / "trending-words.json"};
  std::optional<azookey::host::HttpTextResult> metadata_result_;
  std::optional<azookey::host::HttpDownloadResult> download_result_;
};

TEST_F(TrendingWordHttpIntegrationTest, RealHttpVerifiesIngestsAndPersistsAsset) {
  std::string error;
  const auto hash = azookey::host::ComputeSha256(kTrendingAsset, &error);
  ASSERT_TRUE(hash) << error;
  LocalHttpServer server("", false, 2, 0, 200,
                         {{"/trending-words.json.sha256", *hash + "  trending-words.json\n"},
                          {"/trending-words.json", std::string(kTrendingAsset)}});
  ASSERT_TRUE(server.ok());
  ASSERT_EQ(Fetch(server), azookey::host::TrendingFetchStatus::Ingested);
  ASSERT_TRUE(metadata_result_ && metadata_result_->ok());
  ASSERT_TRUE(download_result_ && download_result_->ok());
  ExpectDownloadRequestsAndCleanStaging(server);
  EXPECT_EQ(ReadFile(cache_), kTrendingAsset);
  EXPECT_EQ(store_.Size(), 2u);
  const auto words = store_.ListByState(azookey::learning::AutoWordState::Pending);
  ASSERT_EQ(words.size(), 2u);
  const auto found = std::find_if(words.begin(), words.end(), [](const auto& word) {
    return word.surface == "新語" && word.reading == "しんご";
  });
  ASSERT_NE(found, words.end());
  EXPECT_EQ(found->source, azookey::learning::AutoWordSource::Trending);
  EXPECT_EQ(found->last_seen_epoch, 100u);
  azookey::learning::AutoWordStore reloaded(store_.path());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.SerializeText(), store_.SerializeText());
}

TEST_F(TrendingWordHttpIntegrationTest, RealHttpShaMismatchPreservesStoreAndCache) {
  const auto before = store_.SerializeText();
  LocalHttpServer server("", false, 2, 0, 200,
                         {{"/trending-words.json.sha256", std::string(64, '0')},
                          {"/trending-words.json", std::string(kTrendingAsset)}});
  ASSERT_TRUE(server.ok());
  EXPECT_EQ(Fetch(server), azookey::host::TrendingFetchStatus::Failed);
  ASSERT_TRUE(metadata_result_ && metadata_result_->ok());
  ASSERT_TRUE(download_result_ && download_result_->error);
  EXPECT_FALSE(download_result_->ok());
  EXPECT_NE(download_result_->error->find("SHA256"), std::string::npos);
  ExpectDownloadRequestsAndCleanStaging(server);
  ExpectOldStoreAndCache(before);
}

TEST_F(TrendingWordHttpIntegrationTest, RealHttpValidHashWithInvalidAssetPreservesStoreAndCache) {
  const std::string invalid_asset =
      R"({"version":1,"generated_at":"2026-10-09T00:00:00Z","words":[)"
      R"({"surface":"新語","reading":"not-kana","rank":1}]})";
  std::string error;
  const auto hash = azookey::host::ComputeSha256(invalid_asset, &error);
  ASSERT_TRUE(hash) << error;
  const auto before = store_.SerializeText();
  LocalHttpServer server(
      "", false, 2, 0, 200,
      {{"/trending-words.json.sha256", *hash}, {"/trending-words.json", invalid_asset}});
  ASSERT_TRUE(server.ok());
  EXPECT_EQ(Fetch(server), azookey::host::TrendingFetchStatus::Failed);
  ASSERT_TRUE(metadata_result_ && metadata_result_->ok());
  ASSERT_TRUE(download_result_ && download_result_->ok());
  ExpectDownloadRequestsAndCleanStaging(server);
  ExpectOldStoreAndCache(before);
}

// DEV-1934: the update check goes through the real downloader to a loopback Releases API.
// The request carries the fixed path and the product version in the User-Agent, and nothing
// that identifies the user or the device.
TEST(UpdateCheckerHttpIntegrationTest, RealHttpRecordsANewerReleaseAndSendsOnlyTheVersion) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  const std::string release =
      R"({"tag_name":"v1.2.0","html_url":"https://github.com/dolquis/azooKey-Desktop/releases/)"
      R"(tag/v1.2.0","prerelease":false,"draft":false})";
  LocalHttpServer server("", false, 1, 0, 200,
                         {{"/repos/dolquis/azooKey-Desktop/releases/latest", release}});
  ASSERT_TRUE(server.ok());
  azookey::host::UpdateCheckerOptions options;
  options.current_version = "1.1.0";
  options.api_base_url = server.url(L"/repos/dolquis/azooKey-Desktop");
  options.status_path = temp.path() / "update-status.json";
  azookey::host::UpdateChecker checker(std::move(options));
  checker.UpdateSettings(true, "stable", 24);
  EXPECT_EQ(checker.CheckOnce(), azookey::host::UpdateCheckStatus::UpdateAvailable);

  const auto request = server.request();
  EXPECT_TRUE(request.starts_with("GET /repos/dolquis/azooKey-Desktop/releases/latest HTTP/1.1"))
      << request;
  EXPECT_NE(request.find("User-Agent: azooKey-Desktop/1.1.0\r\n"), std::string::npos) << request;
  EXPECT_EQ(request.find("Cookie:"), std::string::npos) << request;
  const auto status = ReadFile(temp.path() / "update-status.json");
  EXPECT_NE(status.find(R"("result":"update_available")"), std::string::npos) << status;
  EXPECT_NE(status.find(R"("latestVersion":"1.2.0")"), std::string::npos) << status;
}

TEST(AiHttpTest, PostsToLoopbackAndBoundsResponse) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  for (const size_t size : {3u, 262145u}) {
    LocalHttpServer server(std::string(size, 'a'), false);
    ASSERT_TRUE(server.ok());
    azookey::host::AiBackendOptions options;
    const auto url = server.url();
    options.endpoint = std::string(url.begin(), url.end());
    options.api_key = "test-only-placeholder";
    const auto result = azookey::host::PostAiHttp(
        options, "{}", nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(3));
    server.Wait();
    EXPECT_TRUE(server.request().starts_with("POST /model.gguf/chat/completions "));
    if (size == 3) {
      EXPECT_EQ(result.status, 200u);
      EXPECT_EQ(result.body, "aaa");
    } else
      EXPECT_EQ(result.error, azookey::host::AiErrorClass::Parse);
  }
}
TEST(AiHttpTest, CancelsAndTimesOutWhileWaitingForHeaders) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  for (bool cancel_request : {false, true}) {
    LocalHttpServer server("unused", false, 1, 400);
    ASSERT_TRUE(server.ok());
    azookey::host::AiBackendOptions options;
    const auto url = server.url();
    options.endpoint = std::string(url.begin(), url.end());
    options.api_key = "test-only-placeholder";
    std::atomic<bool> cancel{false};
    std::jthread trigger([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (cancel_request) cancel = true;
    });
    const auto result = azookey::host::PostAiHttp(
        options, "{}", &cancel,
        std::chrono::steady_clock::now() + std::chrono::milliseconds(cancel_request ? 2000 : 100));
    EXPECT_EQ(result.error, cancel_request ? azookey::host::AiErrorClass::Canceled
                                           : azookey::host::AiErrorClass::Timeout);
  }
}
TEST(AiHttpTest, RejectsBrokenProtectedKeyBeforeNetwork) {
  azookey::host::AiBackendOptions options;
  options.api_key = "dpapi:invalid";
  const auto result = azookey::host::PostAiHttp(
      options, "{}", nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(1));
  EXPECT_EQ(result.error, azookey::host::AiErrorClass::KeyReentry);
}
TEST(AiHttpTest, HttpFailuresRemainStatusesAndDoNotExposeProviderBodies) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  for (unsigned status : {400u, 401u, 403u, 429u, 500u}) {
    LocalHttpServer server("must not propagate provider text", false, 1, 0, status);
    ASSERT_TRUE(server.ok());
    azookey::host::AiBackendOptions options;
    const auto url = server.url();
    options.endpoint = std::string(url.begin(), url.end());
    options.api_key = "test-only-placeholder";
    const auto result = azookey::host::PostAiHttp(
        options, "{}", nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(3));
    EXPECT_EQ(result.status, status);
    EXPECT_EQ(result.error, azookey::host::AiErrorClass::None);
    EXPECT_TRUE(result.body.empty());
  }
}
TEST(AiHttpTest, ReadsRetryAfterDelaySecondsFromLoopback) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  for (const auto& [value, expected] :
       {std::pair{"2", 2u}, std::pair{"0002", 2u}, std::pair{"0", 0u},
        std::pair{"99999999999999999999", 120u}, std::pair{"121x", 0u}, std::pair{"-2", 0u},
        std::pair{"", 0u}, std::pair{"Fri, 31 Dec 1999 23:59:59 GMT", 0u}}) {
    SCOPED_TRACE(value);
    HoldingHttpServer server(std::string("HTTP/1.1 429 Too Many Requests\r\nRetry-After: ") +
                             value + "\r\nContent-Length: 0\r\n\r\n");
    ASSERT_TRUE(server.ok());
    azookey::host::AiBackendOptions options;
    const auto url = server.url();
    options.endpoint = std::string(url.begin(), url.end());
    options.api_key = "test-only-placeholder";
    const auto result = azookey::host::PostAiHttp(
        options, "{}", nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(3));
    EXPECT_EQ(result.status, 429u);
    EXPECT_EQ(result.error, azookey::host::AiErrorClass::None);
    EXPECT_EQ(result.retry_after_seconds, expected);
  }
}
// DEV-2178: the default transport logs to the logger the Host passes, which
// writes under the Host's logs directory (`--data-root` moves it).
TEST(AiHttpTest, DefaultTransportLogsToTheGivenLogger) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  azookey::logging::RuntimeLoggerOptions logger_options;
  logger_options.enabled = true;
  logger_options.component = "host";
  logger_options.logs_directory = temp.path() / "logs";
  azookey::logging::RuntimeLogger logger(logger_options);
  LocalHttpServer server("must not propagate provider text", false, 1, 0, 400);
  ASSERT_TRUE(server.ok());
  azookey::host::AiBackendOptions options;
  options.backend = "openai";
  const auto url = server.url();
  options.endpoint = std::string(url.begin(), url.end());
  options.api_key = "test-only-placeholder";
  azookey::host::AiTransformRequest request;
  request.text = "text";
  request.ai_allowed = true;
  request.external_allowed = true;
  const azookey::host::AiBackend backend({}, &logger);
  EXPECT_EQ(backend.Transform(request, options).error_class, azookey::host::AiErrorClass::Parse);
  server.Wait();

  std::string log_text;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(temp.path() / "logs", ec)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path(), std::ios::binary);
    log_text.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(log_text.find("\"event\":\"ai_http_status\""), std::string::npos) << log_text;
  EXPECT_NE(log_text.find("\"status\":400"), std::string::npos) << log_text;
  EXPECT_EQ(log_text.find("must not propagate"), std::string::npos) << log_text;
}
TEST(AiHttpTest, RejectsNonLoopbackPlainHttpBeforeConnecting) {
  azookey::host::AiBackendOptions options;
  options.endpoint = "http://192.0.2.1/v1";
  options.api_key = "test-only-placeholder";
  const auto result = azookey::host::PostAiHttp(
      options, "{}", nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(1));
  EXPECT_EQ(result.error, azookey::host::AiErrorClass::Parse);
}

TEST(HttpDownloaderTest, Sha256MismatchNeverPromotesPartFile) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), false);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";

  azookey::host::HttpDownloader downloader;
  auto result = downloader.Download(Request(server.url(), destination, std::string(64, '0')));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Failed);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_NE(result.error->find("SHA256"), std::string::npos) << *result.error;
  EXPECT_FALSE(std::filesystem::exists(destination));
  const auto part = ReadFile(destination.wstring() + L".part");
  EXPECT_EQ(part, kFixture);
  EXPECT_EQ(result.bytes_received, part.size());
}

TEST(HttpDownloaderTest, ResumesPartFileWithRangeAndPromotesOnlyAfterVerification) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), true);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  constexpr size_t kPrefixSize = 7;
  WriteFile(destination.wstring() + L".part", kFixture.substr(0, kPrefixSize));

  azookey::host::HttpDownloader downloader;
  auto result =
      downloader.Download(Request(server.url(), destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Downloaded);
  EXPECT_TRUE(result.resumed);
  EXPECT_EQ(result.bytes_received, kFixture.size() - kPrefixSize);
  EXPECT_EQ(ReadFile(destination), kFixture);
  EXPECT_FALSE(std::filesystem::exists(destination.wstring() + L".part"));
  EXPECT_NE(server.request().find("Range: bytes=7-"), std::string::npos);
}

// DEV-1821: progress counts the resumed prefix, and the full size is the prefix plus the 206
// response's Content-Length.
TEST(HttpDownloaderTest, ProgressCountsTheResumedPrefixAndTheAnnouncedSize) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), true);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  constexpr size_t kPrefixSize = 7;
  WriteFile(destination.wstring() + L".part", kFixture.substr(0, kPrefixSize));

  std::vector<std::pair<uint64_t, uint64_t>> progress;
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  request.progress = [&progress](uint64_t received, uint64_t total) {
    progress.emplace_back(received, total);
  };
  azookey::host::HttpDownloader downloader;
  const auto result = downloader.Download(request);

  ASSERT_EQ(result.status, azookey::host::HttpDownloadStatus::Downloaded);
  ASSERT_FALSE(progress.empty());
  EXPECT_GT(progress.front().first, kPrefixSize);
  EXPECT_EQ(progress.back().first, kFixture.size());
  for (const auto& [received, total] : progress) EXPECT_EQ(total, kFixture.size());
}

TEST(HttpDownloaderTest, RestartsFromBeginningWhenServerIgnoresRange) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), false);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination.wstring() + L".part", "stale-part");

  azookey::host::HttpDownloader downloader;
  auto result =
      downloader.Download(Request(server.url(), destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Downloaded);
  EXPECT_FALSE(result.resumed);
  EXPECT_EQ(ReadFile(destination), kFixture);
  EXPECT_NE(server.request().find("Range: bytes=10-"), std::string::npos);
}

TEST(HttpDownloaderTest, PromotesCompletePartAfterRangeNotSatisfiable) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), true);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination.wstring() + L".part", kFixture);

  azookey::host::HttpDownloader downloader;
  auto result =
      downloader.Download(Request(server.url(), destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Downloaded);
  EXPECT_TRUE(result.resumed);
  EXPECT_EQ(result.bytes_received, 0u);
  EXPECT_EQ(ReadFile(destination), kFixture);
  EXPECT_FALSE(std::filesystem::exists(destination.wstring() + L".part"));
  EXPECT_NE(server.request().find("Range: bytes=21-"), std::string::npos);
}

TEST(HttpDownloaderTest, RestartsMismatchedCompletePartAfterRangeNotSatisfiable) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), true, 2);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination.wstring() + L".part", std::string(kFixture.size(), 'x'));

  azookey::host::HttpDownloader downloader;
  auto result =
      downloader.Download(Request(server.url(), destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Downloaded);
  EXPECT_FALSE(result.resumed);
  EXPECT_EQ(result.bytes_received, kFixture.size());
  EXPECT_EQ(ReadFile(destination), kFixture);
  EXPECT_FALSE(std::filesystem::exists(destination.wstring() + L".part"));
  EXPECT_NE(server.request(0).find("Range: bytes=21-"), std::string::npos);
  EXPECT_EQ(server.request(1).find("Range:"), std::string::npos);
}

TEST(HttpDownloaderTest, ResponseExceedingMaxBytesDoesNotGrowPartOrPromote) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), true);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  constexpr std::string_view kExistingPart = "GGUF";
  WriteFile(destination.wstring() + L".part", kExistingPart);
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  request.max_bytes = 8;

  azookey::host::HttpDownloader downloader;
  auto result = downloader.Download(request);

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Failed);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_NE(result.error->find("maximum size"), std::string::npos) << *result.error;
  EXPECT_FALSE(std::filesystem::exists(destination));
  EXPECT_EQ(ReadFile(destination.wstring() + L".part"), kExistingPart);
}

TEST(HttpDownloaderTest, ValidExistingFileNeedsNoNetwork) {
  TempDirectory temp;
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, kFixture);

  azookey::host::HttpDownloader downloader;
  auto result = downloader.Download(
      Request(L"http://127.0.0.1:1/unavailable.gguf", destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::AlreadyValid);
  EXPECT_EQ(ReadFile(destination), kFixture);
}

TEST(HttpDownloaderTest, NetworkFailurePreservesExistingFile) {
  TempDirectory temp;
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");

  azookey::host::HttpDownloader downloader;
  auto result = downloader.Download(
      Request(L"http://127.0.0.1:1/unavailable.gguf", destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Failed);
  EXPECT_EQ(ReadFile(destination), "existing-model");
}

TEST(HttpDownloaderTest, RejectsCleartextHttpForNonLoopbackHost) {
  TempDirectory temp;
  const auto destination = temp.path() / "model.gguf";

  azookey::host::HttpDownloader downloader;
  auto result = downloader.Download(
      Request(L"http://example.com/model.gguf", destination, std::string(kFixtureSha256)));

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Failed);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_NE(result.error->find("loopback"), std::string::npos) << *result.error;
  EXPECT_FALSE(std::filesystem::exists(destination));
  EXPECT_FALSE(std::filesystem::exists(destination.wstring() + L".part"));
}

TEST(HttpDownloaderTest, FetchTextGetsBoundedChecksumWithoutUploading) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  const std::string checksum = std::string(kFixtureSha256) + "  trending-words.json\n";
  LocalHttpServer server(checksum, false);
  ASSERT_TRUE(server.ok());
  azookey::host::HttpTextRequest request;
  request.url = server.url();
  request.max_bytes = checksum.size();

  const auto result = azookey::host::HttpDownloader().FetchText(request);
  ASSERT_TRUE(result.ok()) << result.error.value_or("");
  EXPECT_EQ(result.body, checksum);
  const auto sent = server.request();
  EXPECT_TRUE(sent.starts_with("GET /model.gguf "));
  EXPECT_TRUE(sent.ends_with("\r\n\r\n"));
  EXPECT_EQ(sent.find("Range:"), std::string::npos);
}

TEST(HttpDownloaderTest, FetchTextRejectsOversizedResponseAndDiscardsPartialBody) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  LocalHttpServer server(std::string(131072, 'x'), false);
  ASSERT_TRUE(server.ok());
  azookey::host::HttpTextRequest request;
  request.url = server.url();
  request.max_bytes = 65537;

  const auto result = azookey::host::HttpDownloader().FetchText(request);
  EXPECT_FALSE(result.ok());
  EXPECT_TRUE(result.body.empty());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("maximum size"), std::string::npos);
}

TEST(HttpDownloaderTest, FetchTextRejectsHttpErrorsWithoutReturningBody) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  LocalHttpServer server("must not expose error response", false, 1, 0, 503);
  ASSERT_TRUE(server.ok());
  azookey::host::HttpTextRequest request;
  request.url = server.url();
  request.max_bytes = 1024;

  const auto result = azookey::host::HttpDownloader().FetchText(request);
  EXPECT_FALSE(result.ok());
  EXPECT_TRUE(result.body.empty());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("503"), std::string::npos);
}

TEST(HttpDownloaderTest, FetchTextRequiresSizeLimitAndRejectsNonLoopbackHttpAndLocalFiles) {
  azookey::host::HttpTextRequest request;
  request.url = L"http://127.0.0.1:1/unavailable";
  const azookey::host::HttpDownloader downloader;
  EXPECT_FALSE(downloader.FetchText(request).ok());
  request.max_bytes = 1024;
  request.url = L"http://example.com/checksum";
  const auto cleartext = downloader.FetchText(request);
  ASSERT_TRUE(cleartext.error);
  EXPECT_NE(cleartext.error->find("loopback"), std::string::npos);
  request.url = L"file:///C:/checksum.sha256";
  EXPECT_FALSE(downloader.FetchText(request).ok());
}

TEST(HttpDownloaderTest, CancelledDownloadPreservesExistingFileBeforeNetwork) {
  TempDirectory temp;
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");
  auto request =
      Request(L"http://127.0.0.1:1/unavailable", destination, std::string(kFixtureSha256));
  request.cancelled = [] { return true; };
  const auto result = azookey::host::HttpDownloader().Download(request);
  EXPECT_FALSE(result.ok());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("cancelled"), std::string::npos);
  EXPECT_EQ(ReadFile(destination), "existing-model");
  EXPECT_FALSE(std::filesystem::exists(destination.wstring() + L".part"));
}

TEST(HttpDownloaderTest, CancelledDownloadAfterRequestNeverPromotes) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), false);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  request.cancelled = [&] { return !server.request().empty(); };
  const auto result = azookey::host::HttpDownloader().Download(request);
  EXPECT_FALSE(result.ok());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("cancelled"), std::string::npos);
  EXPECT_EQ(ReadFile(destination), "existing-model");
}

TEST(HttpDownloaderTest, NetworkDisallowedReusesVerifiedCopyAndOtherwiseFailsBeforeNetwork) {
  TempDirectory temp;
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, kFixture);
  auto request =
      Request(L"http://127.0.0.1:1/unavailable.gguf", destination, std::string(kFixtureSha256));
  request.network_allowed = [] { return false; };
  EXPECT_EQ(azookey::host::HttpDownloader().Download(request).status,
            azookey::host::HttpDownloadStatus::AlreadyValid);

  WriteFile(destination, "existing-model");
  const auto result = azookey::host::HttpDownloader().Download(request);
  EXPECT_FALSE(result.ok());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("network disabled"), std::string::npos) << *result.error;
  EXPECT_EQ(ReadFile(destination), "existing-model");
  EXPECT_FALSE(std::filesystem::exists(destination.wstring() + L".part"));

  azookey::host::HttpTextRequest text;
  text.url = L"http://127.0.0.1:1/unavailable.sha256";
  text.max_bytes = 1024;
  text.network_allowed = [] { return false; };
  const auto text_result = azookey::host::HttpDownloader().FetchText(text);
  EXPECT_TRUE(text_result.body.empty());
  ASSERT_TRUE(text_result.error);
  EXPECT_NE(text_result.error->find("network disabled"), std::string::npos);
}

TEST(HttpDownloaderTest, NetworkDisallowedAfterRequestNeverPromotes) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), false);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  // Switching to offline once the request reached the server.
  request.network_allowed = [&] { return server.request().empty(); };
  const auto result = azookey::host::HttpDownloader().Download(request);
  EXPECT_FALSE(result.ok());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("cancelled"), std::string::npos);
  EXPECT_EQ(ReadFile(destination), "existing-model");
}

TEST(HttpDownloaderTest, FetchTextCancellationDiscardsResponse) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  LocalHttpServer server(std::string(kFixtureSha256), false);
  ASSERT_TRUE(server.ok());
  azookey::host::HttpTextRequest request;
  request.url = server.url();
  request.max_bytes = 1024;
  request.cancelled = [&] { return !server.request().empty(); };
  const auto result = azookey::host::HttpDownloader().FetchText(request);
  EXPECT_FALSE(result.ok());
  EXPECT_TRUE(result.body.empty());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("cancelled"), std::string::npos);
}

// DEV-1842: a cancellation stops a request that waits for the response headers, without
// waiting for the receive timeout, and runs on the calling thread.
TEST(HttpDownloaderTest, CancellationStopsDownloadWaitingForHeaders) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  HoldingHttpServer server("");
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  request.receive_timeout_ms = kLongReceiveTimeoutMs;
  PolledCancellation cancellation([&] { return server.holding(); });
  request.cancelled = cancellation.callback();
  const auto result = RunBounded<azookey::host::HttpDownloadResult>(
      server, [&] { return azookey::host::HttpDownloader().Download(request); });
  ASSERT_TRUE(result) << "the download did not stop while waiting for the headers";
  EXPECT_FALSE(result->ok());
  EXPECT_EQ(result->bytes_received, 0u);
  ASSERT_TRUE(result->error);
  EXPECT_NE(result->error->find("cancelled"), std::string::npos) << *result->error;
  EXPECT_FALSE(cancellation.called_from_another_thread());
  EXPECT_EQ(ReadFile(destination), "existing-model");
}

// DEV-1842: a cancellation stops a download waiting in the middle of the body; the received
// prefix stays in .part for a later resume and the destination is untouched.
TEST(HttpDownloaderTest, CancellationStopsDownloadWaitingMidBodyAndKeepsPart) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  constexpr size_t kSent = 8;
  HoldingHttpServer server("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(kFixture.size()) +
                           "\r\nConnection: close\r\n\r\n" +
                           std::string(kFixture.substr(0, kSent)));
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  request.receive_timeout_ms = kLongReceiveTimeoutMs;
  std::atomic<uint64_t> received{0};
  request.progress = [&](uint64_t bytes, uint64_t) { received = bytes; };
  PolledCancellation cancellation([&] { return received.load() == kSent; });
  request.cancelled = cancellation.callback();
  const auto result = RunBounded<azookey::host::HttpDownloadResult>(
      server, [&] { return azookey::host::HttpDownloader().Download(request); });
  ASSERT_TRUE(result) << "the download did not stop while waiting for the rest of the body";
  EXPECT_FALSE(result->ok());
  ASSERT_TRUE(result->error);
  EXPECT_NE(result->error->find("cancelled"), std::string::npos) << *result->error;
  EXPECT_FALSE(cancellation.called_from_another_thread());
  EXPECT_EQ(ReadFile(destination), "existing-model");
  const auto part = ReadFile(destination.wstring() + L".part");
  EXPECT_EQ(part, kFixture.substr(0, kSent));
  EXPECT_EQ(result->bytes_received, part.size());
}

TEST(HttpDownloaderTest, CancelledResumeCountsOnlyNewBytesWrittenToPart) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), true);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  const auto part_path = destination.wstring() + L".part";
  constexpr size_t kPrefixSize = 7;
  WriteFile(part_path, kFixture.substr(0, kPrefixSize));

  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  bool wrote_chunk = false;
  request.progress = [&](uint64_t, uint64_t) { wrote_chunk = true; };
  request.cancelled = [&] { return wrote_chunk; };
  const auto result = azookey::host::HttpDownloader().Download(request);

  EXPECT_EQ(result.status, azookey::host::HttpDownloadStatus::Failed);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(*result.error, "HTTP request cancelled");
  EXPECT_FALSE(std::filesystem::exists(destination));
  const auto part = ReadFile(part_path);
  ASSERT_GT(part.size(), kPrefixSize);
  EXPECT_EQ(part, kFixture.substr(0, part.size()));
  EXPECT_EQ(result.bytes_received, part.size() - kPrefixSize);
}

// DEV-1842: FetchText stops the same way while waiting for the headers.
TEST(HttpDownloaderTest, CancellationStopsFetchTextWaitingForHeaders) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  HoldingHttpServer server("");
  ASSERT_TRUE(server.ok());
  azookey::host::HttpTextRequest request;
  request.url = server.url();
  request.max_bytes = 1024;
  request.receive_timeout_ms = kLongReceiveTimeoutMs;
  PolledCancellation cancellation([&] { return server.holding(); });
  request.cancelled = cancellation.callback();
  const auto result = RunBounded<azookey::host::HttpTextResult>(
      server, [&] { return azookey::host::HttpDownloader().FetchText(request); });
  ASSERT_TRUE(result) << "the text request did not stop while waiting for the headers";
  EXPECT_FALSE(result->ok());
  EXPECT_TRUE(result->body.empty());
  ASSERT_TRUE(result->error);
  EXPECT_NE(result->error->find("cancelled"), std::string::npos) << *result->error;
}

// DEV-1842: a WinHTTP failure reported by the asynchronous callback keeps the error shape the
// callers pass on as detail ("<operation> failed (Windows error N)").
TEST(HttpDownloaderTest, ReceiveTimeoutKeepsTheWindowsErrorShape) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  HoldingHttpServer server("");
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  request.receive_timeout_ms = 500;
  const auto result = RunBounded<azookey::host::HttpDownloadResult>(
      server, [&] { return azookey::host::HttpDownloader().Download(request); });
  ASSERT_TRUE(result) << "the receive timeout did not end the download";
  EXPECT_FALSE(result->ok());
  ASSERT_TRUE(result->error);
  // 12002 is ERROR_WINHTTP_TIMEOUT.
  EXPECT_EQ(*result->error, "receiving HTTP response failed (Windows error 12002)");
  EXPECT_FALSE(std::filesystem::exists(destination));
}

// DEV-1842 regression guard: a cancellation that turns true with the last chunk is caught by
// the checks after the read, before the complete .part is promoted.
TEST(HttpDownloaderTest, CancellationArrivingWithTheLastChunkNeverPromotes) {
  WinsockScope winsock;
  ASSERT_TRUE(winsock.ok());
  TempDirectory temp;
  LocalHttpServer server(std::string(kFixture), false);
  ASSERT_TRUE(server.ok());
  const auto destination = temp.path() / "model.gguf";
  WriteFile(destination, "existing-model");
  auto request = Request(server.url(), destination, std::string(kFixtureSha256));
  std::atomic<bool> complete{false};
  request.progress = [&](uint64_t bytes, uint64_t) { complete = bytes == kFixture.size(); };
  request.cancelled = [&] { return complete.load(); };
  const auto result = azookey::host::HttpDownloader().Download(request);
  EXPECT_FALSE(result.ok());
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("cancelled"), std::string::npos) << *result.error;
  EXPECT_EQ(ReadFile(destination), "existing-model");
}

}  // namespace
