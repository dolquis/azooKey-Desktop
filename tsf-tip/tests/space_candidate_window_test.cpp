// DEV-1653: the candidate window that Space opens is built from a live = false
// query, never from the per-key live = true results cached while typing. A
// fake Host answers the two kinds differently so the window shows which one it
// came from.
#include <Windows.h>
#include <gtest/gtest.h>
#include <msctf.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "KeyboardStateGuard.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/tsf/TextService.h"

namespace {

using azookey::ipc::BuildCommitObservationResponse;
using azookey::ipc::BuildHandshakeResponse;
using azookey::ipc::BuildQueryCandidatesResponse;
using azookey::ipc::BuildQueryLiveConversionResponse;
using azookey::ipc::BuildQueryPredictionsResponse;
using azookey::ipc::CandidateField;
using azookey::ipc::CommitObservationResponse;
using azookey::ipc::Envelope;
using azookey::ipc::HandshakeResponse;
using azookey::ipc::MessageType;
using azookey::ipc::NamedPipeServer;
using azookey::ipc::ParseCancel;
using azookey::ipc::ParseCommitObservationRequest;
using azookey::ipc::ParseQueryCandidatesRequest;
using azookey::ipc::ParseQueryPredictionsRequest;
using azookey::ipc::QueryCandidatesResponse;
using azookey::ipc::QueryLiveConversionResponse;
using azookey::ipc::QueryPredictionsResponse;
using azookey::tsf::test::KeyboardStateGuard;

// Answers every edit session as done without running it: the preedit lives in
// the TextService mirror, which is all these tests read.
class SessionContext final : public ITfContext {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfContext) {
      *out = static_cast<ITfContext*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  // Runs on every edit session request, before it is answered.
  std::function<void()> on_edit_session;
  STDMETHODIMP RequestEditSession(TfClientId, ITfEditSession*, DWORD, HRESULT* result) override {
    if (!result) return E_POINTER;
    if (on_edit_session) on_edit_session();
    *result = S_OK;
    return S_OK;
  }
  STDMETHODIMP InWriteSession(TfClientId, BOOL* out) override {
    if (!out) return E_POINTER;
    *out = FALSE;
    return S_OK;
  }
  STDMETHODIMP GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION*, ULONG* fetched) override {
    if (!fetched) return E_POINTER;
    *fetched = 0;
    return E_NOTIMPL;
  }
  STDMETHODIMP SetSelection(TfEditCookie, ULONG, const TF_SELECTION*) override { return S_OK; }
  STDMETHODIMP GetStart(TfEditCookie, ITfRange** range) override {
    if (range) *range = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetEnd(TfEditCookie, ITfRange** range) override {
    if (range) *range = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetActiveView(ITfContextView** view) override {
    if (view) *view = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumViews(IEnumTfContextViews** views) override {
    if (views) *views = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetStatus(TF_STATUS* status) override {
    if (!status) return E_POINTER;
    *status = {};
    return S_OK;
  }
  STDMETHODIMP GetProperty(REFGUID, ITfProperty** property) override {
    if (property) *property = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetAppProperty(REFGUID, ITfReadOnlyProperty** property) override {
    if (property) *property = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP TrackProperties(const GUID**, ULONG, const GUID**, ULONG,
                               ITfReadOnlyProperty** property) override {
    if (property) *property = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumProperties(IEnumTfProperties** properties) override {
    if (properties) *properties = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr** document_mgr) override {
    if (document_mgr) *document_mgr = nullptr;
    return E_NOTIMPL;
  }
  STDMETHODIMP CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup** backup) override {
    if (backup) *backup = nullptr;
    return E_NOTIMPL;
  }
};

class HandshakeTokenGuard {
 public:
  HandshakeTokenGuard() {
    char* existing = nullptr;
    size_t length = 0;
    if (_dupenv_s(&existing, &length, "AZOOKEY_IPC_HANDSHAKE_TOKEN") == 0 &&
        (!existing || !*existing)) {
      installed_ = _putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", "space-window-test-token") == 0;
    }
    std::free(existing);
  }
  ~HandshakeTokenGuard() {
    if (installed_) _putenv_s("AZOOKEY_IPC_HANDSHAKE_TOKEN", "");
  }

 private:
  bool installed_{false};
};

// Generous enough for an instrumented (coverage) run, which is many times slower.
bool WaitUntil(const std::function<bool()>& done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

CandidateField Field(std::string surface, std::string reading = "にほんご") {
  return {std::move(surface), std::move(reading), 1.0, "test"};
}

// The per-key answer for the whole reading is cached: Space makes every
// earlier request stale, so an answer for "に" would not be the one reused.
bool CachedWholeReading(azookey::tsf::TextService& service) {
  const auto cached = service.cached_candidates_for_test();
  return cached.size() == 1u && cached.front().reading == "にほんご";
}

enum class WindowAnswer { List, Empty, Malformed, None };

// live = true answers one candidate, as the Host's live beam does; live = false
// answers the full list once HoldWindow is released. Predictions always answer,
// so their candidates-ready notification can reach the UI thread first.
struct FakeHost {
  bool Start(const std::string& pipe_name) {
    return server.Start(pipe_name, [this](const Envelope& request) -> std::optional<Envelope> {
      Envelope response = request;
      switch (request.type) {
        case MessageType::Handshake: {
          HandshakeResponse payload;
          payload.host_version = "test-host";
          payload.accepted = true;
          payload.capabilities = {"query_live_conversion", "query_predictions",
                                  "english_candidates"};
          payload.number_rewriter = number_rewriter;
          payload.symbol_rewriter = symbol_rewriter;
          payload.calculator_rewriter = calculator_rewriter.load();
          response.payload_json = BuildHandshakeResponse(payload);
          return response;
        }
        case MessageType::QueryCandidates: {
          const auto payload = ParseQueryCandidatesRequest(request.payload_json);
          QueryCandidatesResponse result;
          if (payload && payload->live) {
            ++live_queries;
            {
              std::unique_lock lock(hold_mutex_);
              if (payload->reading == held_live_reading_) {
                ++held_live_queries;
                hold_cv_.wait(lock, [&] { return payload->reading != held_live_reading_; });
              }
            }
            // Each per-key answer carries the reading it was asked for.
            result.candidates = {Field("日本語", payload->reading)};
          } else {
            window_request_id.store(request.request_id);
            ++window_queries;
            {
              std::unique_lock lock(hold_mutex_);
              hold_cv_.wait(lock, [this] { return !hold_window_; });
            }
            const auto answer = window_answer.load();
            if (answer == WindowAnswer::None) return std::nullopt;
            if (answer == WindowAnswer::Malformed) {
              response.payload_json = "[]";  // Not an object: the parse fails.
              return response;
            }
            if (answer == WindowAnswer::List)
              result.candidates = {Field("日本語"), Field("二本後"), Field("ニホンゴ")};
          }
          response.payload_json = BuildQueryCandidatesResponse(result);
          return response;
        }
        case MessageType::QueryLiveConversion: {
          ++live_conversions;
          QueryLiveConversionResponse result;
          result.surface = "日本語";
          result.confidence = 0.9;
          response.payload_json = BuildQueryLiveConversionResponse(result);
          return response;
        }
        case MessageType::QueryPredictions: {
          ++prediction_queries;
          if (const auto payload = ParseQueryPredictionsRequest(request.payload_json);
              payload && payload->kana == "にほんご") {
            ++whole_prediction_queries;
            std::unique_lock lock(hold_mutex_);
            hold_cv_.wait(lock, [this] { return !hold_prediction_; });
          }
          QueryPredictionsResponse result;
          result.predictions.push_back({"日本語入力", "にほんごにゅうりょく", 1.0, "model", ""});
          response.payload_json = BuildQueryPredictionsResponse(result);
          return response;
        }
        case MessageType::Cancel:
          if (const auto cancel = ParseCancel(request.payload_json))
            last_cancelled_id.store(cancel->target_request_id);
          ++cancels;
          return std::nullopt;
        case MessageType::CommitObservation: {
          if (const auto payload = ParseCommitObservationRequest(request.payload_json)) {
            std::lock_guard lock(hold_mutex_);
            observation_ids_.push_back(payload->observation_id);
          }
          CommitObservationResponse ack;
          ack.ok = true;
          response.payload_json = BuildCommitObservationResponse(ack);
          return response;
        }
        default:
          return std::nullopt;
      }
    });
  }

  NamedPipeServer server;
  std::atomic<int> live_queries{0};
  std::atomic<int> live_conversions{0};
  std::atomic<int> window_queries{0};
  std::atomic<int> prediction_queries{0};
  std::atomic<int> whole_prediction_queries{0};
  std::atomic<int> held_live_queries{0};
  std::atomic<int> cancels{0};
  std::atomic<uint64_t> window_request_id{0};
  std::atomic<uint64_t> last_cancelled_id{0};
  std::atomic<WindowAnswer> window_answer{WindowAnswer::List};
  std::atomic<bool> calculator_rewriter{false};
  // Set before Start: what the handshake turns on in the TIP.
  bool number_rewriter{false};
  bool symbol_rewriter{false};

  // Holds every window answer until ReleaseWindow, so a test can run UI work
  // while the answer is known to be outstanding.
  void HoldWindow() {
    std::lock_guard lock(hold_mutex_);
    hold_window_ = true;
  }
  void ReleaseWindow() {
    {
      std::lock_guard lock(hold_mutex_);
      hold_window_ = false;
    }
    hold_cv_.notify_all();
  }
  // Holds the per-key answers for `reading` until ReleaseLive.
  void HoldLive(std::string reading) {
    std::lock_guard lock(hold_mutex_);
    held_live_reading_ = std::move(reading);
  }
  void ReleaseLive() {
    HoldLive({});
    hold_cv_.notify_all();
  }
  // Holds the predictions for the whole reading until ReleasePrediction.
  void HoldPrediction() {
    std::lock_guard lock(hold_mutex_);
    hold_prediction_ = true;
  }
  void ReleasePrediction() {
    {
      std::lock_guard lock(hold_mutex_);
      hold_prediction_ = false;
    }
    hold_cv_.notify_all();
  }
  std::vector<std::string> ObservationIds() {
    std::lock_guard lock(hold_mutex_);
    return observation_ids_;
  }

 private:
  std::mutex hold_mutex_;
  std::vector<std::string> observation_ids_;
  std::condition_variable hold_cv_;
  bool hold_window_{false};
  bool hold_prediction_{false};
  std::string held_live_reading_;
};

std::string PipeName(const char* tag) {
  return std::string("\\\\.\\pipe\\azookey-space-window-") + tag + "-" +
         std::to_string(GetCurrentProcessId());
}

struct HarnessOptions {
  bool live_conversion{false};
  bool prediction{false};
  bool secure{false};
};

class SpaceWindowHarness {
 public:
  SpaceWindowHarness(const std::string& pipe_name, HarnessOptions options) {
    service.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
    if (options.secure) service.set_privacy_settings_for_test(R"({"privacy":{"mode":"secure"}})");
    service.set_live_conversion_for_test(options.live_conversion);
    service.set_prediction_enabled_for_test(options.prediction);
    // No query has a wall-clock deadline (DEV-1830): a starved test thread
    // must not turn a held window answer into the local fallback. The
    // late-answer tests end the wait with expire_query_deadline_for_test.
    service.set_query_deadline_ms_for_test(0);
    service.set_window_query_deadline_ms_for_test(0);
    service.set_ipc_pipe_name_for_test(pipe_name);
    service.start_ipc_worker_for_test();
  }
  ~SpaceWindowHarness() {
    service.stop_ipc_worker_for_test();
    service.Deactivate();
  }

  // The handshake has told the TIP which rewriters are on.
  bool WaitForHost() {
    return WaitUntil([&] {
      return service.ipc_connection_state_for_test() == azookey::tsf::IpcConnectionState::Ready;
    });
  }

  BOOL Press(WPARAM key) {
    keyboard_state.Reapply();
    BOOL eaten = FALSE;
    EXPECT_TRUE(SUCCEEDED(service.OnKeyDown(&context, key, 0, &eaten))) << "key " << key;
    return eaten;
  }

  void TypeNihongo() {
    for (const WPARAM key : {'N', 'I', 'H', 'O', 'N', 'G', 'O'}) ASSERT_TRUE(Press(key));
    ASSERT_EQ(service.input_state_for_test().confirmed_kana(), "にほんご");
  }

  // Ends the outstanding window query's wait as its deadline would, once the
  // Host has it; returns after the TIP has counted the miss (DEV-1830).
  void ExpireWindowQuery(const FakeHost& host) {
    ASSERT_TRUE(WaitUntil([&] { return host.window_queries.load() == 1; }));
    service.expire_query_deadline_for_test();
    ASSERT_TRUE(WaitUntil([&] { return !service.query_deadline_expire_pending_for_test(); }));
  }

  // Returns once the worker has sent whatever it still had to ask. It drains
  // the queue, then sends a waiting query, and a prediction only in a round
  // without a query, so an observation may arrive two rounds ahead of it.
  void WaitForIdleWorker(FakeHost& host) {
    for (int round = 0; round < 3; ++round) {
      const size_t arrived = host.ObservationIds().size();
      service.post_commit_observation_for_test("かな", Field("仮名", "かな"));
      ASSERT_TRUE(WaitUntil([&] { return host.ObservationIds().size() > arrived; }));
    }
  }

  // Runs every candidates-ready notification on the UI thread, as the message
  // loop would, until the window shows `count` candidates.
  std::vector<std::string> WaitForWindow(size_t count) {
    WaitUntil([&] {
      service.process_candidates_ready_for_test();
      return service.shown_candidates_for_test().size() == count;
    });
    return Shown();
  }

  // Waits for any window, for the late-answer tests whose fallback length
  // depends on the local katakana forms.
  std::vector<std::string> WaitForAnyWindow() {
    WaitUntil([&] {
      service.process_candidates_ready_for_test();
      return !service.shown_candidates_for_test().empty();
    });
    return Shown();
  }

  std::vector<std::string> Shown() const {
    std::vector<std::string> surfaces;
    for (const auto& field : service.shown_candidates_for_test()) surfaces.push_back(field.surface);
    return surfaces;
  }

  HandshakeTokenGuard token;
  KeyboardStateGuard keyboard_state;
  SessionContext context;
  azookey::tsf::TextService service;
};

const std::vector<std::string> kWindow = {"日本語", "二本後", "ニホンゴ"};

bool Contains(const std::vector<std::string>& surfaces, const std::string& surface) {
  return std::find(surfaces.begin(), surfaces.end(), surface) != surfaces.end();
}

TEST(TsfTipSpaceCandidateWindowTest, OpensFromTheWindowQueryEvenWithAPerKeyCache) {
  const auto pipe_name = PipeName("cache");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  {
    SpaceWindowHarness h(pipe_name, {});
    h.TypeNihongo();
    // The per-key live answer has arrived, so the old path would open from it.
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));
    ASSERT_GT(host.live_queries.load(), 0);

    EXPECT_TRUE(h.Press(VK_SPACE));
    EXPECT_EQ(h.WaitForWindow(kWindow.size()), kWindow);
    EXPECT_EQ(host.window_queries.load(), 1);
  }
  host.server.Stop();
}

TEST(TsfTipSpaceCandidateWindowTest, LiveConversionAlsoOpensFromTheWindowQuery) {
  const auto pipe_name = PipeName("live");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  {
    SpaceWindowHarness h(pipe_name, {.live_conversion = true});
    h.TypeNihongo();
    EXPECT_TRUE(h.Press(VK_SPACE));
    EXPECT_EQ(h.WaitForWindow(kWindow.size()), kWindow);
    EXPECT_EQ(host.window_queries.load(), 1);
    EXPECT_EQ(host.live_queries.load(), 0);
  }
  host.server.Stop();
}

// 5f25ceb4: a prediction answer (or any other candidates-ready notification)
// handled before the window answer must not end the wait for it.
TEST(TsfTipSpaceCandidateWindowTest, EarlierReadyNotificationsDoNotEndTheWait) {
  const auto pipe_name = PipeName("ready");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {.prediction = true});
    h.TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));
    // A prediction answer is delivered and not yet applied, so its
    // candidates-ready work runs below while the window answer is outstanding.
    ASSERT_TRUE(WaitUntil([&] { return h.service.has_prediction_result_for_test(); }));
    ASSERT_GT(host.prediction_queries.load(), 0);

    EXPECT_TRUE(h.Press(VK_SPACE));
    // The Host holds the window answer while these notifications run.
    ASSERT_TRUE(WaitUntil([&] { return host.window_queries.load() == 1; }));
    for (int i = 0; i < 10; ++i) {
      h.service.process_candidates_ready_for_test();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(h.service.has_prediction_result_for_test());
    EXPECT_TRUE(h.service.input_state_for_test().awaiting_candidates());
    host.ReleaseWindow();
    EXPECT_EQ(h.WaitForWindow(kWindow.size()), kWindow);
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// DEV-1813: a second Space while the answer is outstanding waits for the
// window and moves to the second candidate; the query is not sent again.
TEST(TsfTipSpaceCandidateWindowTest, SecondSpaceDuringTheWaitSelectsTheSecondCandidate) {
  const auto pipe_name = PipeName("second-space");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {});
    h.TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));
    EXPECT_TRUE(h.Press(VK_SPACE));
    ASSERT_TRUE(WaitUntil([&] { return host.window_queries.load() == 1; }));
    ASSERT_TRUE(h.service.input_state_for_test().awaiting_candidates());
    EXPECT_TRUE(h.Press(VK_SPACE));
    ASSERT_EQ(h.service.window_waiting_key_count_for_test(), 1u);
    host.ReleaseWindow();
    EXPECT_EQ(h.WaitForWindow(kWindow.size()), kWindow);
    EXPECT_EQ(h.service.window_waiting_key_count_for_test(), 0u);
    EXPECT_EQ(h.service.input_state_for_test().selected_index(), 1u);
    EXPECT_EQ(host.window_queries.load(), 1);
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// DEV-1813: past the TIP deadline the window opens from the per-key and local
// candidates, and the keys that waited run in it.
TEST(TsfTipSpaceCandidateWindowTest, KeysWaitingPastTheDeadlineRunInTheLateWindow) {
  const auto pipe_name = PipeName("late-replay");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {});
    h.TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));
    EXPECT_TRUE(h.Press(VK_SPACE));
    EXPECT_TRUE(h.Press(VK_SPACE));
    ASSERT_EQ(h.service.window_waiting_key_count_for_test(), 1u);
    h.ExpireWindowQuery(host);
    const auto window = h.WaitForAnyWindow();
    ASSERT_GT(window.size(), 1u);
    EXPECT_EQ(window.front(), "日本語");
    EXPECT_EQ(h.service.window_waiting_key_count_for_test(), 0u);
    EXPECT_EQ(h.service.input_state_for_test().selected_index(), 1u);
    EXPECT_EQ(host.window_queries.load(), 1);
    host.ReleaseWindow();
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// A window query past the TIP deadline puts the per-key live answer for the
// same reading ahead of the TIP-local kana candidates.
TEST(TsfTipSpaceCandidateWindowTest, LateWindowQueryPutsThePerKeyCandidatesFirst) {
  const auto pipe_name = PipeName("late");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {});
    h.TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));

    EXPECT_TRUE(h.Press(VK_SPACE));
    h.ExpireWindowQuery(host);
    const auto window = h.WaitForAnyWindow();
    ASSERT_FALSE(window.empty());
    EXPECT_EQ(window.front(), "日本語");
    EXPECT_TRUE(Contains(window, "にほんご"));
    EXPECT_EQ(host.window_queries.load(), 1);
    host.ReleaseWindow();
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// With live conversion the preedit shows the live surface; a late window
// answer keeps it first instead of reverting the preedit to kana.
TEST(TsfTipSpaceCandidateWindowTest, LateWindowQueryKeepsTheLiveConversionSurface) {
  const auto pipe_name = PipeName("late-live");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {.live_conversion = true});
    h.TypeNihongo();
    // The answer for the whole reading has to be in before Space: Space makes
    // every earlier request stale, and a live answer for "に" does not count.
    ASSERT_TRUE(WaitUntil(
        [&] { return h.service.live_conversion_result_reading_for_test() == "にほんご"; }));

    EXPECT_TRUE(h.Press(VK_SPACE));
    h.ExpireWindowQuery(host);
    const auto window = h.WaitForAnyWindow();
    ASSERT_FALSE(window.empty());
    EXPECT_EQ(window.front(), "日本語");
    EXPECT_TRUE(Contains(window, "にほんご"));
    host.ReleaseWindow();
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// A secure context never reuses an answer ranked with its context or learning.
TEST(TsfTipSpaceCandidateWindowTest, SecureLateWindowQueryUsesOnlyLocalCandidates) {
  const auto pipe_name = PipeName("late-secure");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {.secure = true});
    h.TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));

    EXPECT_TRUE(h.Press(VK_SPACE));
    h.ExpireWindowQuery(host);
    const auto window = h.WaitForAnyWindow();
    ASSERT_FALSE(window.empty());
    EXPECT_EQ(window.front(), "にほんご");
    EXPECT_FALSE(Contains(window, "日本語"));
    host.ReleaseWindow();
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// A new connection may be a new Host, so the per-key answer does not survive it.
TEST(TsfTipSpaceCandidateWindowTest, ReconnectDropsThePerKeyCandidates) {
  const auto pipe_name = PipeName("late-reconnect");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldWindow();
  {
    SpaceWindowHarness h(pipe_name, {});
    h.TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return CachedWholeReading(h.service); }));
    h.service.stop_ipc_worker_for_test();
    h.service.start_ipc_worker_for_test();

    EXPECT_TRUE(h.Press(VK_SPACE));
    h.ExpireWindowQuery(host);
    const auto window = h.WaitForAnyWindow();
    ASSERT_FALSE(window.empty());
    EXPECT_EQ(window.front(), "にほんご");
    EXPECT_FALSE(Contains(window, "日本語"));
    host.ReleaseWindow();
  }
  host.ReleaseWindow();
  host.server.Stop();
}

// DEV-2628: which code path Space takes to its window query.
enum class SpacePath { Core, SymbolRewriter, EnglishCandidates };

// Delivers the per-key answer of the last key at the last moment it still
// counts: Space is being handled and its own query is not sent yet.
class LiveAnswerDuringSpace {
 public:
  LiveAnswerDuringSpace(FakeHost& host, SpaceWindowHarness& harness, std::string reading)
      : host_(host), harness_(harness), reading_(std::move(reading)) {}
  ~LiveAnswerDuringSpace() {
    harness_.service.set_before_candidate_query_hook_for_test(nullptr, nullptr);
  }

  // Call once the Host holds the answer. `or_cancelled`: Space may cancel the
  // query before this point, and the answer then never reaches the cache.
  // `skip`: how many of these moments pass before the answer is delivered.
  void Arm(bool or_cancelled = false, int skip = 0) {
    or_cancelled_ = or_cancelled;
    skip_ = skip;
    cancels_before_ = host_.cancels.load();
    harness_.service.set_before_candidate_query_hook_for_test(&Deliver, this);
  }
  bool delivered() const { return delivered_; }

 private:
  static void Deliver(void* context) {
    auto& self = *static_cast<LiveAnswerDuringSpace*>(context);
    if (self.skip_-- > 0) return;
    self.harness_.service.set_before_candidate_query_hook_for_test(nullptr, nullptr);
    self.host_.ReleaseLive();
    self.delivered_ = WaitUntil([&] {
      const auto cached = self.harness_.service.cached_candidates_for_test();
      return (!cached.empty() && cached.front().reading == self.reading_) ||
             (self.or_cancelled_ && self.host_.cancels.load() > self.cancels_before_);
    });
  }

  FakeHost& host_;
  SpaceWindowHarness& harness_;
  const std::string reading_;
  bool or_cancelled_{false};
  int skip_{0};
  int cancels_before_{0};
  bool delivered_{false};
};

class SpaceDuringTheLiveAnswerTest : public testing::TestWithParam<SpacePath> {
 protected:
  void SetUp() override {
    host.symbol_rewriter = GetParam() == SpacePath::SymbolRewriter;
    pipe_name = PipeName("raced");
    ASSERT_TRUE(host.Start(pipe_name));
    host.HoldWindow();
    host.HoldLive("にほんご");
    h = std::make_unique<SpaceWindowHarness>(pipe_name, HarnessOptions{});
    ASSERT_TRUE(h->WaitForHost());
    if (GetParam() == SpacePath::EnglishCandidates)
      h->service.set_english_candidates_for_test(true);
    h->TypeNihongo();
    ASSERT_TRUE(WaitUntil([&] { return host.held_live_queries.load() == 1; }));

    LiveAnswerDuringSpace race(host, *h, "にほんご");
    race.Arm();
    ASSERT_TRUE(h->Press(VK_SPACE));
    ASSERT_TRUE(race.delivered());
    ASSERT_EQ(h->service.core_input_active_for_test(), GetParam() == SpacePath::Core);
    // The notification of the per-key answer is handled before the window's.
    h->service.process_candidates_ready_for_test();
    ASSERT_EQ(h->Shown(), std::vector<std::string>{});
    ASSERT_TRUE(Waiting());
    ASSERT_TRUE(WaitUntil([&] { return host.window_queries.load() == 1; }));
  }
  void TearDown() override {
    host.ReleaseLive();
    host.ReleaseWindow();
    h.reset();
    host.server.Stop();
  }

  bool Waiting() {
    return h->service.candidate_window_show_pending_for_test() &&
           (GetParam() != SpacePath::Core ||
            h->service.input_state_for_test().awaiting_candidates());
  }
  // Neither side of the wait is left, and no window opened.
  bool WaitEnds() {
    return WaitUntil([&] {
             h->service.process_candidates_ready_for_test();
             return !h->service.candidate_window_show_pending_for_test() &&
                    !h->service.input_state_for_test().awaiting_candidates();
           }) &&
           h->service.shown_candidates_for_test().empty();
  }

  std::string pipe_name;
  FakeHost host;
  std::unique_ptr<SpaceWindowHarness> h;
};

INSTANTIATE_TEST_SUITE_P(Paths, SpaceDuringTheLiveAnswerTest,
                         testing::Values(SpacePath::Core, SpacePath::SymbolRewriter,
                                         SpacePath::EnglishCandidates),
                         [](const testing::TestParamInfo<SpacePath>& info) {
                           switch (info.param) {
                             case SpacePath::Core:
                               return "Core";
                             case SpacePath::SymbolRewriter:
                               return "SymbolRewriter";
                             default:
                               return "EnglishCandidates";
                           }
                         });

// DEV-2628: a per-key answer that arrives while Space is being handled opens no
// window; the answer to the query that Space sent does.
TEST_P(SpaceDuringTheLiveAnswerTest, OpensFromTheWindowQuery) {
  host.ReleaseWindow();
  EXPECT_EQ(h->WaitForWindow(kWindow.size()), kWindow);
  EXPECT_EQ(host.window_queries.load(), 1);
}

// The wait ends without an answer too: past the deadline with the late window,
// on an empty or a malformed answer so that the next Space asks again, and at
// once on Esc.
TEST_P(SpaceDuringTheLiveAnswerTest, DeadlineOpensTheLateWindow) {
  h->ExpireWindowQuery(host);
  const auto window = h->WaitForAnyWindow();
  ASSERT_FALSE(window.empty());
  EXPECT_EQ(window.front(), "日本語");
  EXPECT_TRUE(Contains(window, "にほんご"));
  EXPECT_FALSE(h->service.candidate_window_show_pending_for_test());
}

TEST_P(SpaceDuringTheLiveAnswerTest, EmptyAnswerEndsTheWait) {
  host.window_answer.store(WindowAnswer::Empty);
  host.ReleaseWindow();
  ASSERT_TRUE(WaitEnds());
  host.window_answer.store(WindowAnswer::List);
  EXPECT_TRUE(h->Press(VK_SPACE));
  EXPECT_EQ(h->WaitForWindow(kWindow.size()), kWindow);
  EXPECT_EQ(host.window_queries.load(), 2);
}

TEST_P(SpaceDuringTheLiveAnswerTest, MalformedAnswerEndsTheWait) {
  host.window_answer.store(WindowAnswer::Malformed);
  host.ReleaseWindow();
  ASSERT_TRUE(WaitEnds());
  host.window_answer.store(WindowAnswer::List);
  EXPECT_TRUE(h->Press(VK_SPACE));
  EXPECT_EQ(h->WaitForWindow(kWindow.size()), kWindow);
  EXPECT_EQ(host.window_queries.load(), 2);
}

// A Host that goes away leaves its query for the next one; the next Space opens
// the local candidates instead of waiting (legacy-parity-spec §1.2).
TEST_P(SpaceDuringTheLiveAnswerTest, SpaceAfterADisconnectOpensTheLocalWindow) {
  host.window_answer.store(WindowAnswer::None);
  host.ReleaseWindow();
  host.server.Stop();
  ASSERT_TRUE(WaitUntil([&] { return h->service.ipc_host_unavailable_for_test(); }));
  EXPECT_TRUE(h->Press(VK_SPACE));
  EXPECT_TRUE(Contains(h->WaitForAnyWindow(), "にほんご"));
  EXPECT_FALSE(h->service.candidate_window_show_pending_for_test());
  EXPECT_FALSE(h->service.input_state_for_test().awaiting_candidates());
}

TEST_P(SpaceDuringTheLiveAnswerTest, EscEndsTheWait) {
  EXPECT_TRUE(h->Press(VK_ESCAPE));
  EXPECT_TRUE(h->service.preedit_kana_.empty());
  EXPECT_TRUE(WaitEnds());

  // The answer that Esc gave up on still arrives. The TIP reads a connection in
  // order, so it has handled that answer once the option of a later handshake is
  // in effect; unlike a key, a handshake leaves the query id alone.
  host.ReleaseWindow();
  host.calculator_rewriter.store(true);
  h->service.request_host_option_refresh_for_test();
  ASSERT_TRUE(WaitUntil([&] { return h->service.calculator_rewriter_enabled_for_test(); }));
  EXPECT_TRUE(WaitEnds());
  EXPECT_EQ(host.window_queries.load(), 1);
  // DEV-2684: nor does it stay behind for a later window.
  EXPECT_TRUE(h->service.cached_candidates_for_test().empty());
}

// DEV-2684: Esc cancels the window query on every path, and only that query: an
// observation that waits behind it still reaches the Host.
TEST_P(SpaceDuringTheLiveAnswerTest, EscCancelsTheWindowQueryAndKeepsAnObservation) {
  h->service.post_commit_observation_for_test("かな", Field("仮名", "かな"));
  const auto queued = h->service.last_queued_commit_observation_for_test();
  ASSERT_TRUE(queued);
  EXPECT_TRUE(h->Press(VK_ESCAPE));
  // Released first: a Cancel whose own connection times out goes over the one
  // that the held answer blocks.
  host.ReleaseWindow();
  EXPECT_TRUE(
      WaitUntil([&] { return host.last_cancelled_id.load() == host.window_request_id.load(); }));
  EXPECT_TRUE(WaitUntil([&] { return !host.ObservationIds().empty(); }));
  EXPECT_EQ(host.ObservationIds(), std::vector<std::string>{queued->observation_id});
}

// DEV-2684: the answer may also come in while Esc updates the text, before the
// query is cancelled (the core path cancels first).
TEST_P(SpaceDuringTheLiveAnswerTest, EscDropsAnAnswerThatArrivesDuringIt) {
  bool delivered = false;
  h->context.on_edit_session = [&] {
    if (delivered || !h->service.cached_candidates_for_test().empty()) return;
    host.ReleaseWindow();
    delivered = WaitUntil([&] {
      return !h->service.cached_candidates_for_test().empty() || host.cancels.load() > 0;
    });
  };
  EXPECT_TRUE(h->Press(VK_ESCAPE));
  h->context.on_edit_session = nullptr;
  EXPECT_TRUE(delivered);
  EXPECT_TRUE(h->service.cached_candidates_for_test().empty());
  EXPECT_TRUE(WaitEnds());
}

// DEV-2684: a local window that opened without the Host leaves the query for the
// next Host. Esc takes that query back, and so does Abort, which is Esc for an
// app that draws the list (tsf-deep-integration-spec §2.3).
TEST_P(SpaceDuringTheLiveAnswerTest, ClosingTheLocalWindowLeavesNoQueryForTheNextHost) {
  host.window_answer.store(WindowAnswer::None);
  for (const bool abort : {false, true}) {
    SCOPED_TRACE(abort ? "Abort" : "Esc");
    host.ReleaseWindow();
    host.server.Stop();
    ASSERT_TRUE(WaitUntil([&] { return h->service.ipc_host_unavailable_for_test(); }));
    if (abort) h->TypeNihongo();
    ASSERT_TRUE(h->Press(VK_SPACE));
    ASSERT_TRUE(Contains(h->WaitForAnyWindow(), "にほんご"));
    if (abort) {
      const auto behavior = h->service.candidate_list_behavior_for_test();
      ASSERT_TRUE(behavior);
      EXPECT_EQ(behavior->Abort(), S_OK);
    } else {
      EXPECT_TRUE(h->Press(VK_ESCAPE));
    }
    EXPECT_TRUE(h->service.preedit_kana_.empty());

    const int window_queries = host.window_queries.load();
    const int live_queries = host.live_queries.load();
    ASSERT_TRUE(host.Start(pipe_name));
    ASSERT_TRUE(h->WaitForHost());
    ASSERT_NO_FATAL_FAILURE(h->WaitForIdleWorker(host));
    EXPECT_EQ(host.window_queries.load(), window_queries);
    EXPECT_EQ(host.live_queries.load(), live_queries);
  }
}

// DEV-2684: how far the prediction for the reading got when the input is
// cancelled outside the core path.
enum class PredictionStage { Unsent, InFlight, Delivered };

class PredictionOfCancelledInputTest : public testing::TestWithParam<PredictionStage> {
 protected:
  void SetUp() override {
    host.symbol_rewriter = true;
    ASSERT_TRUE(host.Start(pipe_name));
    h = std::make_unique<SpaceWindowHarness>(pipe_name, HarnessOptions{.prediction = true});
    ASSERT_TRUE(h->WaitForHost());
  }
  void TearDown() override {
    host.ReleaseLive();
    host.ReleaseWindow();
    host.ReleasePrediction();
    h.reset();
    host.server.Stop();
  }
  void WaitForStage() {
    if (GetParam() == PredictionStage::InFlight)
      ASSERT_TRUE(WaitUntil([&] { return host.whole_prediction_queries.load() == 1; }));
    if (GetParam() == PredictionStage::Delivered)
      ASSERT_TRUE(WaitUntil([&] { return h->service.has_prediction_result_for_test(); }));
  }
  // The composition is gone; `sent` is how often its prediction was asked for.
  void ExpectNoPrediction(int sent) {
    EXPECT_TRUE(h->service.preedit_kana_.empty());
    EXPECT_EQ(h->service.pending_prediction_generation_for_test(), 0u);
    ASSERT_NO_FATAL_FAILURE(h->WaitForIdleWorker(host));
    EXPECT_FALSE(h->service.has_prediction_result_for_test());
    h->service.process_candidates_ready_for_test();
    EXPECT_EQ(host.whole_prediction_queries.load(), sent);
    EXPECT_EQ(h->service.shown_prediction_count_for_test(), 0u);
    EXPECT_FALSE(h->service.prediction_window_visible_for_test());
  }

  const std::string pipe_name = PipeName("cancelled-prediction");
  FakeHost host;
  std::unique_ptr<SpaceWindowHarness> h;
};

INSTANTIATE_TEST_SUITE_P(Stages, PredictionOfCancelledInputTest,
                         testing::Values(PredictionStage::Unsent, PredictionStage::InFlight,
                                         PredictionStage::Delivered),
                         [](const testing::TestParamInfo<PredictionStage>& info) {
                           switch (info.param) {
                             case PredictionStage::Unsent:
                               return "Unsent";
                             case PredictionStage::InFlight:
                               return "InFlight";
                             default:
                               return "Delivered";
                           }
                         });

TEST_P(PredictionOfCancelledInputTest, EscWhileTheWindowIsAwaitedDropsIt) {
  const bool unsent = GetParam() == PredictionStage::Unsent;
  host.HoldWindow();
  // The held per-key answer keeps the worker from getting to the prediction.
  if (unsent) host.HoldLive("にほんご");
  if (GetParam() == PredictionStage::InFlight) host.HoldPrediction();
  h->TypeNihongo();
  if (unsent) {
    ASSERT_TRUE(WaitUntil([&] { return host.held_live_queries.load() == 1; }));
    ASSERT_NE(h->service.pending_prediction_generation_for_test(), 0u);
  }
  ASSERT_NO_FATAL_FAILURE(WaitForStage());
  ASSERT_TRUE(h->Press(VK_SPACE));
  ASSERT_FALSE(h->service.core_input_active_for_test());
  EXPECT_TRUE(h->Press(VK_ESCAPE));
  host.ReleaseLive();
  host.ReleaseWindow();
  host.ReleasePrediction();
  ExpectNoPrediction(unsent ? 0 : 1);
}

// The local window opens without the Host, and the prediction goes to the next
// Host behind it.
TEST_P(PredictionOfCancelledInputTest, ClosingTheLocalWindowDropsIt) {
  for (const bool abort : {false, true}) {
    SCOPED_TRACE(abort ? "Abort" : "Esc");
    host.server.Stop();
    ASSERT_TRUE(WaitUntil([&] { return h->service.ipc_host_unavailable_for_test(); }));
    host.whole_prediction_queries.store(0);
    h->TypeNihongo();
    ASSERT_TRUE(h->Press(VK_SPACE));
    ASSERT_TRUE(Contains(h->WaitForAnyWindow(), "にほんご"));
    ASSERT_FALSE(h->service.core_input_active_for_test());
    ASSERT_NE(h->service.pending_prediction_generation_for_test(), 0u);
    const bool unsent = GetParam() == PredictionStage::Unsent;
    if (GetParam() == PredictionStage::InFlight) host.HoldPrediction();
    if (!unsent) {
      ASSERT_TRUE(host.Start(pipe_name));
      ASSERT_NO_FATAL_FAILURE(WaitForStage());
    }
    if (abort) {
      const auto behavior = h->service.candidate_list_behavior_for_test();
      ASSERT_TRUE(behavior);
      EXPECT_EQ(behavior->Abort(), S_OK);
    } else {
      EXPECT_TRUE(h->Press(VK_ESCAPE));
    }
    host.ReleasePrediction();
    if (unsent) ASSERT_TRUE(host.Start(pipe_name));
    ExpectNoPrediction(unsent ? 0 : 1);
  }
}

// DEV-2628: Space on a reading of punctuation alone sends no query and opens the
// fixed candidates; the answer for the reading before a Backspace is not one.
TEST(TsfTipSpaceCandidateWindowTest, PunctuationWindowIgnoresAnEarlierLiveAnswer) {
  const auto pipe_name = PipeName("raced-punctuation");
  FakeHost host;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldLive("、あ");
  {
    SpaceWindowHarness h(pipe_name, {});
    ASSERT_TRUE(h.WaitForHost());
    ASSERT_TRUE(h.Press(VK_OEM_COMMA));
    ASSERT_TRUE(h.Press('A'));
    ASSERT_TRUE(WaitUntil([&] { return host.held_live_queries.load() == 1; }));
    ASSERT_TRUE(h.Press(VK_BACK));
    ASSERT_EQ(h.service.input_state_for_test().confirmed_kana(), "、");

    LiveAnswerDuringSpace race(host, h, "、あ");
    race.Arm(/*or_cancelled=*/true);
    ASSERT_TRUE(h.Press(VK_SPACE));
    ASSERT_TRUE(race.delivered());
    const auto shown = h.service.shown_candidates_for_test();
    ASSERT_FALSE(shown.empty());
    EXPECT_EQ(shown.front().surface, "、");
    EXPECT_FALSE(h.service.candidate_window_show_pending_for_test());
    EXPECT_EQ(host.window_queries.load(), 0);
    host.ReleaseLive();
  }
  host.server.Stop();
}

// DEV-2628: with only the number rewriter on, Space opens the candidates it
// already has; without any it sends the window query and does not open from the
// per-key answer that is still on its way.
TEST(TsfTipSpaceCandidateWindowTest, NumberRewriterSpaceBeforeTheLiveAnswerAsksForTheWindow) {
  const auto pipe_name = PipeName("raced-number");
  FakeHost host;
  host.number_rewriter = true;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldLive("にほんご");
  {
    SpaceWindowHarness h(pipe_name, {});
    ASSERT_TRUE(h.WaitForHost());
    for (const WPARAM key : {'N', 'I', 'H', 'O', 'N', 'G', 'O'}) ASSERT_TRUE(h.Press(key));
    ASSERT_EQ(h.service.preedit_kana_, "にほんご");
    ASSERT_TRUE(WaitUntil([&] { return host.held_live_queries.load() == 1; }));
    ASSERT_TRUE(h.Press(VK_SPACE));
    ASSERT_FALSE(h.service.core_input_active_for_test());
    ASSERT_TRUE(h.service.candidate_window_show_pending_for_test());
    host.ReleaseLive();
    EXPECT_EQ(h.WaitForAnyWindow(), kWindow);
    EXPECT_EQ(host.window_queries.load(), 1);
    EXPECT_FALSE(h.service.candidate_window_show_pending_for_test());
  }
  host.server.Stop();
}

// DEV-2628: Space that completes the romaji ("n" to "ん") on that path opens the
// window of the completed reading, whichever per-key answer reaches the cache
// while it is handled: the one for the reading before it, or the one to the
// per-key query that completing it sends.
void ExpectFlushingSpaceOpensTheWindowQuery(const std::string& answered_reading, int skip) {
  const auto pipe_name = PipeName("raced-flush");
  FakeHost host;
  host.number_rewriter = true;
  ASSERT_TRUE(host.Start(pipe_name));
  host.HoldLive("にほn");
  {
    SpaceWindowHarness h(pipe_name, {});
    ASSERT_TRUE(h.WaitForHost());
    // Only a custom table shows a pending "n" as typed, so that completing it
    // changes the reading.
    h.service.set_romaji_table_for_test(
        azookey::core::CustomRomajiLoader::Parse("ni\tに\nho\tほ\nn\tん\n").table);
    for (const WPARAM key : {'N', 'I', 'H', 'O', 'N'}) ASSERT_TRUE(h.Press(key));
    ASSERT_TRUE(WaitUntil([&] { return host.held_live_queries.load() == 1; }));

    LiveAnswerDuringSpace race(host, h, answered_reading);
    race.Arm(/*or_cancelled=*/false, skip);
    ASSERT_TRUE(h.Press(VK_SPACE));
    ASSERT_TRUE(race.delivered());
    ASSERT_FALSE(h.service.core_input_active_for_test());
    ASSERT_EQ(h.service.preedit_kana_, "にほん");
    EXPECT_EQ(h.WaitForAnyWindow(), kWindow);
    EXPECT_EQ(host.window_queries.load(), 1);
  }
  host.server.Stop();
}

TEST(TsfTipSpaceCandidateWindowTest, FlushingSpaceIgnoresTheAnswerBeforeTheFlush) {
  ExpectFlushingSpaceOpensTheWindowQuery("にほn", 0);
}

TEST(TsfTipSpaceCandidateWindowTest, FlushingSpaceIgnoresTheAnswerToItsPerKeyQuery) {
  ExpectFlushingSpaceOpensTheWindowQuery("にほん", 1);
}

}  // namespace
