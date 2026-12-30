#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "InteractionDriver.h"

#include <Windows.h>
#include <icu.h>
#include <initguid.h>
#include <inputscope.h>
#include <msctf.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "DocumentFakes.h"
#include "KeyboardStateGuard.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/Dispatcher.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/LearningDataManager.h"
#include "azookey/host/RequestScheduler.h"
#include "azookey/host/SettingsStore.h"
#include "azookey/ipc/NamedPipeTransport.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/UserDictionary.h"
#include "azookey/tsf/TextService.h"

namespace azookey::tsf::test {
namespace {

namespace json = azookey::ipc::json;
using Clock = std::chrono::steady_clock;

constexpr char kTokenVariable[] = "AZOOKEY_IPC_HANDSHAKE_TOKEN";

double Milliseconds(Clock::duration duration) {
  return std::chrono::duration<double, std::milli>(duration).count();
}

std::string Utf8Path(const std::filesystem::path& path) {
  const auto text = path.generic_u8string();
  return {reinterpret_cast<const char*>(text.data()), text.size()};
}

std::wstring ToWide(const std::string& text) {
  if (text.empty()) return {};
  const int size = static_cast<int>(text.size());
  const int length =
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
  if (length <= 0) throw std::invalid_argument("the text is not valid UTF-8");
  std::wstring wide(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), size, wide.data(), length);
  return wide;
}

std::string ToUtf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int size = static_cast<int>(text.size());
  const int length =
      WideCharToMultiByte(CP_UTF8, 0, text.data(), size, nullptr, 0, nullptr, nullptr);
  std::string utf8(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), size, utf8.data(), length, nullptr, nullptr);
  return utf8;
}

// Sets a variable of this process and puts the earlier value back.
class EnvironmentGuard {
 public:
  EnvironmentGuard(const char* name, const std::string& value) : name_(name) {
    char* existing = nullptr;
    size_t length = 0;
    if (_dupenv_s(&existing, &length, name) == 0 && existing) previous_ = existing;
    std::free(existing);
    if (_putenv_s(name, value.c_str()) != 0)
      throw std::runtime_error(std::string("cannot set ") + name);
  }
  ~EnvironmentGuard() { _putenv_s(name_, previous_.c_str()); }
  EnvironmentGuard(const EnvironmentGuard&) = delete;
  EnvironmentGuard& operator=(const EnvironmentGuard&) = delete;

 private:
  const char* name_;
  std::string previous_;
};

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    std::random_device random;
    for (int attempt = 0; attempt < 100; ++attempt) {
      path_ = std::filesystem::temp_directory_path() /
              ("azookey-interaction-" + std::to_string(random()) + "-" + std::to_string(random()));
      if (std::filesystem::create_directory(path_)) return;
    }
    throw std::runtime_error("failed to reserve a temporary directory");
  }
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
    if (error) std::fprintf(stderr, "temporary directory cleanup failed: %d\n", error.value());
  }
  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

constexpr host::LearningDataStore kLearningStores[] = {
    host::LearningDataStore::Learning, host::LearningDataStore::UserDictionary,
    host::LearningDataStore::Typo, host::LearningDataStore::AutoWord};

}  // namespace

// The construction order of inference-host/src/main.cpp. The stores outlive the
// engine, which flushes them when it goes, and the directory outlives both.
struct InteractionHost::Impl {
  explicit Impl(const InteractionHostOptions& host_options)
      : options(host_options),
        settings_store(WriteSettings()),
        learning_store(directory.path() / "learning.tsv"),
        english_store(directory.path() / "english_learning.tsv"),
        user_dictionary(directory.path() / "user_dict.tsv"),
        typo_store(directory.path() / "typo_corrections.tsv"),
        auto_word_store(directory.path() / "auto_words.tsv") {
    if (const auto loaded = settings_store.Load();
        loaded.status != host::SettingsLoadStatus::Loaded)
      throw std::runtime_error("the run's settings were not loaded: " + loaded.error.value_or(""));
    // These two return false for a missing file, which is what a new directory has.
    (void)learning_store.Load();
    (void)english_store.Load();
    if (!user_dictionary.Load() || !auto_word_store.Load())
      throw std::runtime_error("cannot start from empty learning stores");
    const auto now = static_cast<uint64_t>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    if (typo_store.Load(now).mode != learning::TypoLearningMode::V2)
      throw std::runtime_error("cannot start from an empty typo store");

    auto config = host::ApplyRuntimeSettingsToEngineConfig(
        host::EngineConfig{}, settings_store.settings(), host::BackendKind::Cpu);
    config.backend = host::BackendKind::Cpu;
    config.model_path = options.model.empty() ? std::string() : Utf8Path(options.model);
    auto converter = std::make_unique<core::SimpleConverter>();
    if (!options.converter_tsv.empty() && !converter->LoadFromTsv(Utf8Path(options.converter_tsv)))
      throw std::runtime_error("cannot read the converter TSV: " + Utf8Path(options.converter_tsv));
    engine = std::make_unique<host::InferenceEngine>(std::move(converter), &learning_store, config);
    // Before the first lookup: the dictionaries of the user's profile and of the
    // executable's directory are never read.
    engine->SetBundledEnglishDictionaryForTests(directory.path() / "english-words-bundled.tsv",
                                                Utf8Path(EnglishDictionary()));
    engine->SetTinyRerankerModelDirectories({}, {});
    engine->SetUserDictionary(&user_dictionary);
    {
      const auto privacy = settings_store.LockPrivacyPolicy();
      engine->SetTypoWritesSuspended(privacy.privacy_mode_secure);
      engine->SetTinyRerankerPrivacyMode(privacy.privacy_mode_secure);
      engine->SetExposureTracePolicy(config.exposure_trace_enabled,
                                     !privacy.policy.secure && privacy.policy.learning_allowed);
    }
    engine->SetTypoStore(&typo_store);
    engine->SetAutoWordStore(&auto_word_store);
    engine->SetEnglishLearningStore(&english_store);
    LoadDictionaries();
    if (!options.model.empty() && !engine->LoadModel())
      throw std::runtime_error("failed to load the model: " +
                               engine->health_snapshot().last_error.value_or(""));

    dispatcher_config.host_version = "interaction-eval";
    dispatcher_config.protocol_version = ipc::kHandshakeProtocolVersion;
    dispatcher_config.host_generation_id = "interaction-eval";
    dispatcher_config.handshake_token = kToken;
    dispatcher_config.models_dir = directory.path() / "models";
  }

  std::filesystem::path EnglishDictionary() const { return directory.path() / "english-words.tsv"; }

  json::Object Overrides() const {
    return {{"customRomajiTablePath", Utf8Path(directory.path() / "romaji.tsv")},
            {"inlineEnglishDictionaryPath", Utf8Path(EnglishDictionary())},
            {"punctuationRulesPath", Utf8Path(directory.path() / "punctuation-rules.tsv")}};
  }

  std::filesystem::path WriteSettings() const {
    const auto path = directory.path() / "settings.json";
    std::ofstream file(path, std::ios::binary);
    file << json::Stringify(Overrides());
    file.close();
    if (!file) throw std::runtime_error("cannot write the run's settings");
    return path;
  }

  // As azookey_bench: a layer that is there but cannot be read, or a directory
  // without a layer, would measure another configuration than the recorded one.
  void LoadDictionaries() {
    if (options.dictionary_directory.empty()) return;
    bool any_loaded = false;
    for (const auto& layer : engine->LoadBundledDictionaryLayers(options.dictionary_directory)) {
      const bool required = layer.name == "lattice_core.azdic" ||
                            std::filesystem::exists(options.dictionary_directory / layer.name);
      if (!layer.loaded && required)
        throw std::runtime_error("cannot load " + layer.name + ": " + layer.error);
      any_loaded = any_loaded || (layer.loaded && layer.name != "lattice_core.azdic");
    }
    if (!any_loaded) throw std::runtime_error("no bundled dictionary layer in the directory");
  }

  ipc::NamedPipeServer::MessageHandler Connect() {
    auto dispatcher =
        std::make_shared<host::Dispatcher>(engine.get(), &scheduler, &user_dictionary,
                                           dispatcher_config, &settings_store, &auto_word_store);
    return [this, dispatcher](const ipc::Envelope& request) {
      const auto query = request.type == ipc::MessageType::QueryCandidates
                             ? ipc::ParseQueryCandidatesRequest(request.payload_json)
                             : std::nullopt;
      const bool window = query && !query->live && query->emoji_trigger.empty();
      const auto start = Clock::now();
      auto response = dispatcher->Dispatch(request);
      if (window && options.change_window_answer) options.change_window_answer(*query, response);
      if (window) Record(*query, response, Milliseconds(Clock::now() - start));
      return response;
    };
  }

  // Before the answer leaves, so it is there once the TIP has the candidates.
  void Record(const ipc::QueryCandidatesRequest& request,
              const std::optional<ipc::Envelope>& response, double elapsed_ms) {
    InteractionQuery query;
    query.reading = request.reading;
    query.remaining_reading = request.remaining_reading;
    query.left_context = request.left_context;
    query.mixed_english = request.mixed_english;
    query.learning_allowed = request.learning_allowed;
    query.max_candidates = request.max_candidates;
    query.elapsed_ms = elapsed_ms;
    query.answered = response.has_value();
    // A cut-off can leave the error of an earlier query, so it goes first.
    if (query.answered && !options.model.empty()) {
      const auto stats = engine->last_zenzai_decode_stats();
      query.model_deadline = stats && stats->deadline_exceeded;
      query.model_error = !query.model_deadline && engine->effective_last_error().has_value();
    }
    if (response) {
      const auto payload = response->type == ipc::MessageType::QueryCandidates
                               ? ipc::ParseQueryCandidatesResponse(response->payload_json)
                               : std::nullopt;
      if (!payload) {
        query.error = "not a candidates answer: " + response->payload_json;
      } else {
        query.candidates = payload->candidates.size();
        if (!payload->ok || payload->error) query.error = payload->error.value_or("not ok");
      }
    }
    const std::lock_guard lock(queries_mutex);
    queries.push_back(std::move(query));
  }

  static inline const std::string kToken = std::string(32, 'a');

  InteractionHostOptions options;
  TemporaryDirectory directory;
  // The TIP reads the token from the environment before the user's profile.
  EnvironmentGuard token{kTokenVariable, kToken};
  EnvironmentGuard log{"AZOOKEY_LOG", "0"};
  host::SettingsStore settings_store;
  learning::LearningStore learning_store;
  learning::LearningStore english_store;
  learning::UserDictionary user_dictionary;
  learning::TypoLearningStore typo_store;
  learning::AutoWordStore auto_word_store;
  std::unique_ptr<host::InferenceEngine> engine;
  host::RequestScheduler scheduler;
  host::DispatcherConfig dispatcher_config;
  std::string pipe_name;
  unsigned starts{0};
  mutable std::mutex queries_mutex;
  std::vector<InteractionQuery> queries;
  // Last, so no request runs while the rest goes away.
  ipc::NamedPipeServer server;
};

InteractionHost::InteractionHost(const InteractionHostOptions& options)
    : impl_(std::make_unique<Impl>(options)) {}

InteractionHost::~InteractionHost() { Stop(); }

void InteractionHost::Start() {
  // A name of its own for each start, so a late connection of an earlier
  // sentence cannot reach this one.
  impl_->pipe_name = "\\\\.\\pipe\\azookey-interaction-" + std::to_string(GetCurrentProcessId()) +
                     "-" + std::to_string(reinterpret_cast<uintptr_t>(impl_.get())) + "-" +
                     std::to_string(++impl_->starts);
  ipc::NamedPipeServer::ConnectionFactory factory = [impl = impl_.get()] {
    return impl->Connect();
  };
  if (!impl_->server.Start(impl_->pipe_name, std::move(factory)))
    throw std::runtime_error("failed to start the Host pipe");
}

void InteractionHost::Stop() { impl_->server.Stop(); }

const std::string& InteractionHost::pipe_name() const { return impl_->pipe_name; }

std::vector<InteractionQuery> InteractionHost::queries() const {
  const std::lock_guard lock(impl_->queries_mutex);
  return impl_->queries;
}

void InteractionHost::ClearQueries() {
  const std::lock_guard lock(impl_->queries_mutex);
  impl_->queries.clear();
}

size_t InteractionHost::LearnedEntries() {
  size_t total = 0;
  for (const auto store : kLearningStores)
    total += impl_->engine->ListLearningEntries(store, "", 0, 1).total;
  return total;
}

bool InteractionHost::ResetLearning() {
  bool reset = true;
  for (const auto store : kLearningStores) {
    if (impl_->engine->ResetLearningStore(store) != host::InferenceEngine::ResetOutcome::Reset)
      reset = false;
  }
  // Neither a slow sentence before this one, nor its learning, changes the next.
  impl_->engine->ResetNllBreakerForBench();
  return reset && LearnedEntries() == 0;
}

json::Object InteractionHost::SettingsOverrides() const {
  // The values are paths of this run alone, so only the keys are compared.
  json::Object overrides;
  for (const auto& [key, value] : impl_->Overrides()) overrides.emplace(key, "temporary");
  return overrides;
}

json::Object InteractionHost::EngineKeys() const {
  const auto config = impl_->engine->config();
  const auto model_threads = impl_->engine->model_thread_count();
  const int threads = model_threads ? *model_threads : config.inference_threads.value_or(1);
  // The Fast lane (a machine on battery) decodes one beam and runs no NLL pass.
  const bool fast_lane = config.inference_lane == host::InferenceLane::Fast;
  const bool has_model = !impl_->options.model.empty();
  const auto& typo_nll = config.typo_hypothesis_nll;
  json::Object keys = {
      {"backend", "cpu"},
      {"lattice", config.lattice.enabled ? "on" : "off"},
      {"lattice_with_model",
       config.lattice.with_model
           ? "k=" + std::to_string(config.lattice.with_model_paths) + ";band=" +
                 (config.lattice.with_model_band == host::LatticeModelBand::BelowModelLowest
                      ? "lowest"
                      : "best")
           : "off"},
      {"n_best", static_cast<uint64_t>(config.max_candidates)},
      {"nll", config.nll.enabled ? "on" : "off"},
      {"thread_count", threads},
      {"typo_correction_mode", config.typo_correction_mode},
      // The engine's setting, as for nll; without a model there is nothing to score with.
      {"typo_hyp_nll",
       has_model && typo_nll.enabled && !fast_lane
           ? std::string(typo_nll.prompt == host::TypoHypothesisNllPrompt::TypedReading
                             ? "typed"
                             : "hypothesis") +
                 ";n=" + std::to_string(typo_nll.top_n) +
                 ";budget=" + std::to_string(typo_nll.budget_ms)
           : "off"},
  };
  // The Zenzai decoder's own limit is 4 beams (kMaxModelCandidates).
  if (has_model)
    keys.emplace("beam_width",
                 static_cast<uint64_t>(fast_lane ? 1u : (std::min)(config.max_candidates, 4u)));
  return keys;
}

namespace {

// The TextService on a document of its own, typing into the Host's pipe.
class TipSession final : public ConversionSession {
 public:
  TipSession(InteractionHost& host, const std::string& left_context,
             const InteractionRunOptions& options)
      : host_(host), wait_limit_(options.wait_limit), left_context_(ToWide(left_context)) {
    context_.Attach(new HeapComFake<DocumentContext>());
    context_->run_edit_session = true;
    document_ = context_->document;
    document_->text = left_context_;
    document_->start = document_->end = static_cast<LONG>(left_context_.size());
    service_.set_foreground_app_for_test({"notepad.exe", "Notepad", true});
    service_.set_live_conversion_for_test(false);
    service_.set_query_deadline_ms_for_test(options.deadlines.per_key_ms);
    service_.set_window_query_deadline_ms_for_test(options.deadlines.window_ms);
    service_.set_ipc_pipe_name_for_test(host.pipe_name());
    service_.start_ipc_worker_for_test();
  }

  ~TipSession() override {
    service_.stop_ipc_worker_for_test();
    service_.Deactivate();
  }

  void Connect() {
    WaitFor("connection_timeout",
            [&] { return service_.ipc_connection_state_for_test() == IpcConnectionState::Ready; });
    if (!service_.resolve_learning_allowed_for_test(context_.Get()))
      throw InteractionFailure("learning_not_allowed", "the TIP does not allow learning");
  }

  void Type(char key) override { SendKey(VirtualKey(key), false, first_step_); }

  void Press(InteractionKey key) override {
    first_step_ = false;
    switch (key) {
      case InteractionKey::Space:
        AwaitTypedReading();
        return SendKey(VK_SPACE, false, false);
      case InteractionKey::Down:
        return SendKey(VK_DOWN, false, false);
      case InteractionKey::Enter:
        return SendKey(VK_RETURN, false, false);
      case InteractionKey::ShiftLeft:
        return SendKey(VK_LEFT, true, false);
      case InteractionKey::ShiftRight:
        return SendKey(VK_RIGHT, true, false);
      case InteractionKey::Backspace:
        return SendKey(VK_BACK, false, false);
    }
  }

  std::vector<std::string> AwaitCandidates(const std::string& reading) override {
    const auto waiting = [&] {
      const auto& state = service_.input_state_for_test();
      return state.awaiting_candidates() || state.awaiting_segment_candidates();
    };
    WaitFor("candidates_timeout", [&] {
      if (waiting()) service_.process_candidates_ready_for_test();
      return !waiting();
    });

    // The answer the TIP now shows is the last one to this reading; the ones to
    // the lengths a resize passed through come before it.
    const auto queries = host_.queries();
    const auto unread = queries.begin() + static_cast<std::ptrdiff_t>(read_queries_);
    const auto query =
        std::find_if(queries.rbegin(), std::make_reverse_iterator(unread),
                     [&](const InteractionQuery& entry) { return entry.reading == reading; });
    if (query == std::make_reverse_iterator(unread))
      throw InteractionFailure("no_host_query", "the Host was not asked for \"" + reading + "\"");
    read_queries_ = queries.size();
    if (!query->answered)
      throw InteractionFailure("no_host_answer", "the Host did not answer \"" + reading + "\"");
    if (!query->error.empty()) throw InteractionFailure("host_error", query->error);
    // The mixed conversion has a deadline of its own (650 ms), so its candidates
    // would depend on the speed of the machine.
    if (query->mixed_english)
      throw InteractionFailure("mixed_english", "the TIP asked for the mixed conversion");
    if (query->candidates == 0) return {};

    const auto& state = service_.input_state_for_test();
    if (state.kind() != core::InputStateKind::Selecting)
      throw InteractionFailure("window_not_open",
                               "no candidates are shown for \"" + reading + "\"");
    if (state.FirstSegmentReading() != reading)
      throw InteractionFailure("reading_changed", "expected \"" + reading + "\", now \"" +
                                                      state.FirstSegmentReading() + "\"");
    const auto shown = service_.shown_candidates_for_test();
    std::vector<std::string> surfaces;
    for (const auto& candidate : state.candidates()) surfaces.push_back(candidate.surface);
    if (!std::equal(
            shown.begin(), shown.end(), surfaces.begin(), surfaces.end(),
            [](const auto& field, const auto& surface) { return field.surface == surface; }))
      throw InteractionFailure("window_mismatch", "the window and the state list other candidates");
    if (std::any_of(shown.begin(), shown.end(),
                    [](const auto& field) { return field.source == "fallback"; }))
      throw InteractionFailure("local_fallback", "the TIP shows its local candidates");
    return surfaces;
  }

  std::string Reading() override {
    const auto& state = service_.input_state_for_test();
    return state.kind() == core::InputStateKind::Idle ? std::string() : state.Reading();
  }

  std::string SelectedSurface() override {
    const auto& state = service_.input_state_for_test();
    if (state.selected_index() >= state.candidates().size()) return {};
    return state.candidates()[state.selected_index()].surface;
  }

  std::string Committed() override {
    if (service_.input_state_for_test().kind() != core::InputStateKind::Idle)
      throw InteractionFailure("not_committed", "a composition is left");
    if (!document_->text.starts_with(left_context_))
      throw InteractionFailure("left_context_changed", "the text before the sentence changed");
    return ToUtf8(document_->text.substr(left_context_.size()));
  }

  double sentence_ms() const { return Milliseconds(last_return_ - first_key_); }
  const std::vector<double>& preedit_ms() const { return preedit_ms_; }
  size_t keys_without_write() const { return keys_without_write_; }

 private:
  // Each key asks the Host for its reading. The TIP can take an answer that
  // arrives while it handles Space for the window's, and the shorter per-key
  // list would open (DEV-2628), so Space waits until the TIP holds the last answer.
  void AwaitTypedReading() {
    const std::string reading = Reading();
    if (!document_->text.ends_with(ToWide(reading)))
      throw InteractionFailure("preedit_not_written", "\"" + reading + "\" is not in the text");
    WaitFor("typed_answer_timeout", [&] {
      const auto cached = service_.cached_candidates_for_test();
      return std::any_of(cached.begin(), cached.end(),
                         [&](const auto& candidate) { return candidate.reading == reading; });
    });
  }

  static WPARAM VirtualKey(char key) {
    if (key >= 'a' && key <= 'z') return static_cast<WPARAM>(key - 'a' + 'A');
    if (key >= '0' && key <= '9') return static_cast<WPARAM>(key);
    if (key == '-') return VK_OEM_MINUS;
    throw InteractionFailure("data", std::string("no key types \"") + key + "\"");
  }

  void SendKey(WPARAM key, bool shift, bool measure) {
    keyboard_.SetDown(VK_SHIFT, shift);
    const int writes = document_->writes;
    const auto start = Clock::now();
    // The document stamps a write only when it holds a time.
    document_->write_time = start;
    BOOL eaten = FALSE;
    const HRESULT hr = service_.OnKeyDown(context_.Get(), key, 0, &eaten);
    const auto end = Clock::now();
    if (shift) keyboard_.SetDown(VK_SHIFT, false);
    if (FAILED(hr) || !eaten)
      throw InteractionFailure("key_not_eaten", "virtual key " + std::to_string(key));
    if (first_key_ == Clock::time_point{}) first_key_ = start;
    last_return_ = end;
    if (!measure) return;
    if (document_->writes == writes) {
      ++keys_without_write_;
    } else {
      preedit_ms_.push_back(Milliseconds(*document_->write_time - start));
    }
  }

  // Polls the state without sleeping, so a wait adds no time of its own.
  template <typename Done>
  void WaitFor(const char* failure, Done done) {
    const auto limit = Clock::now() + wait_limit_;
    while (!done()) {
      if (Clock::now() >= limit) throw InteractionFailure(failure, "the wait limit passed");
      std::this_thread::yield();
    }
  }

  InteractionHost& host_;
  std::chrono::milliseconds wait_limit_;
  std::wstring left_context_;
  OemCompositionTranslationGuard oem_{&TranslateUsLayoutForTest};
  AsciiDecimalDigitTranslationGuard digits_;
  KeyboardStateGuard keyboard_;
  Microsoft::WRL::ComPtr<DocumentContext> context_;
  std::shared_ptr<BracketDocument> document_;
  TextService service_;
  bool first_step_{true};
  size_t read_queries_{0};
  Clock::time_point first_key_{};
  Clock::time_point last_return_{};
  std::vector<double> preedit_ms_;
  size_t keys_without_write_{0};
};

// Runs `body` on a fresh connection, from empty stores and back to them.
template <typename Body>
void WithSession(InteractionHost& host, const std::string& left_context,
                 const InteractionRunOptions& options, Body body) {
  if (host.LearnedEntries() != 0)
    throw InteractionFailure("learning_not_empty", "the stores hold rows of an earlier sentence");
  struct Cleanup {
    InteractionHost& host;
    bool done{false};
    bool Run() {
      done = true;
      host.Stop();
      return host.ResetLearning();
    }
    // The sentence has failed already; rows left behind fail the next one.
    ~Cleanup() {
      try {
        if (!done && !Run()) std::fprintf(stderr, "failed to empty the learning stores\n");
      } catch (const std::exception& error) {
        std::fprintf(stderr, "failed to empty the learning stores: %s\n", error.what());
      } catch (...) {
        std::fprintf(stderr, "failed to empty the learning stores: unknown error\n");
      }
    }
  } cleanup{host};
  host.ClearQueries();
  host.Start();
  {
    TipSession session(host, left_context, options);
    session.Connect();
    body(session);
  }
  if (!cleanup.Run())
    throw InteractionFailure("learning_not_reset", "the learning stores could not be emptied");
}

}  // namespace

InteractionResult RunInteractionCase(InteractionHost& host, const InteractionCase& item,
                                     const InteractionRunOptions& options) {
  InteractionResult result;
  result.item = item;
  try {
    WithSession(host, item.left_context, options, [&](TipSession& session) {
      struct Collect {
        InteractionHost& host;
        InteractionResult& result;
        TipSession& session;
        ~Collect() {
          result.queries = host.queries();
          for (const auto& query : result.queries) {
            if (query.elapsed_ms > kProductWindowDeadlineMs) ++result.late_answers;
            if (query.model_deadline) ++result.model_deadline_answers;
            if (query.model_error) ++result.model_error_answers;
          }
          result.preedit_ms = session.preedit_ms();
          result.keys_without_write = session.keys_without_write();
        }
      } collect{host, result, session};
      result.outcome = RunInteractionPolicy(item, session);
      result.sentence_ms = session.sentence_ms();
      if (options.before_disconnect) options.before_disconnect();
    });
    // Without the left context, which is not part of the comparison.
    WithSession(host, "", options, [&](TipSession& session) {
      for (const char key : JoinSegments(item.segments, &InteractionSegment::keys))
        session.Type(key);
      session.Press(InteractionKey::Enter);
      result.loss = MeasureTextLoss(JoinSegments(item.segments, &InteractionSegment::reading),
                                    session.Committed());
    });
  } catch (const InteractionFailure& failure) {
    result.failure_kind = failure.kind();
    result.failure_detail = failure.what();
  } catch (const std::exception& error) {
    result.failure_kind = "error";
    result.failure_detail = error.what();
  }
  return result;
}

std::vector<InteractionCase> LoadInteractionCases(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("cannot open " + Utf8Path(path));
  std::vector<InteractionCase> cases;
  std::set<std::string> ids;
  std::string line;
  for (size_t number = 1; std::getline(file, line); ++number) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    const auto fail = [&](const std::string& what) {
      throw std::runtime_error(Utf8Path(path) + ":" + std::to_string(number) + ": " + what);
    };
    const auto value = json::Parse(line);
    if (!value || !value->IsObject()) fail("not a JSON object");
    const auto text = [&](const json::Value& object, const char* key) {
      const auto found = object.GetString(key);
      if (!found || found->empty()) fail(std::string("no ") + key);
      return *found;
    };
    InteractionCase item;
    item.id = text(*value, "id");
    if (!ids.insert(item.id).second) fail("the id is used twice");
    (void)text(*value, "provenance");
    item.left_context = value->GetString("left_context").value_or("");
    const auto* categories = value->GetArray("category");
    if (!categories || categories->empty()) fail("no category");
    for (const auto& category : *categories) {
      if (!category.IsString()) fail("a category is not a string");
      item.category.push_back(category.AsString());
    }
    const auto* segments = value->GetArray("segments");
    if (!segments || segments->empty()) fail("no segments");
    for (const auto& segment : *segments) {
      if (!segment.IsObject()) fail("a segment is not an object");
      item.segments.push_back(
          {text(segment, "keys"), text(segment, "reading"), text(segment, "surface")});
    }
    cases.push_back(std::move(item));
  }
  if (cases.empty()) throw std::runtime_error(Utf8Path(path) + ": no sentence");
  return cases;
}

std::vector<std::string> InteractionSubgroups(const std::string& surface,
                                              const std::string& reading) {
  const auto points = InteractionCodePoints(surface);
  const auto any = [&](auto matches) { return std::any_of(points.begin(), points.end(), matches); };
  const auto in = [](char32_t point, char32_t first, char32_t last) {
    return point >= first && point <= last;
  };
  std::vector<std::string> groups;
  if (any([&](char32_t c) { return in(c, U'0', U'9') || in(c, U'０', U'９'); }))
    groups.push_back("digit");
  if (any([&](char32_t c) {
        return in(c, U'A', U'Z') || in(c, U'a', U'z') || in(c, U'Ａ', U'Ｚ') || in(c, U'ａ', U'ｚ');
      }))
    groups.push_back("latin");
  if (any([&](char32_t c) {
        const auto mask = U_GET_GC_MASK(static_cast<UChar32>(c));
        if (mask & U_GC_S_MASK) return true;
        return (mask & U_GC_P_MASK & ~(U_GC_PS_MASK | U_GC_PE_MASK)) != 0 &&
               std::u32string_view(U"、。，．・").find(c) == std::u32string_view::npos;
      }))
    groups.push_back("symbol");
  if (InteractionCodePoints(reading).size() >= 20) groups.push_back("long");
  if (any([&](char32_t c) { return in(c, U'ァ', U'ヺ'); })) groups.push_back("katakana");
  return groups;
}

double InteractionPercentile(std::vector<double> values, double fraction) {
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  return values[static_cast<size_t>(fraction * static_cast<double>(values.size() - 1))];
}

namespace {

json::Value Count(size_t count) { return static_cast<uint64_t>(count); }

json::Object CountsJson(const InteractionCounts& counts) {
  return {{"candidate_moves", counts.candidate_moves},
          {"resizes", counts.resizes},
          {"partial_commits", counts.partial_commits},
          {"deletions", counts.deletions},
          {"retypes", counts.retypes},
          {"total", counts.Total()}};
}

// A percentile without a sample is null, never 0.
json::Value PercentileJson(const std::vector<double>& values, double fraction) {
  if (values.empty()) return json::Null{};
  return InteractionPercentile(values, fraction);
}

json::Object GroupJson(const std::vector<const InteractionResult*>& results) {
  InteractionCounts sum;
  std::vector<int> totals;
  std::vector<double> sentence_ms;
  std::vector<double> preedit_ms;
  size_t unedited = 0;
  size_t failed = 0;
  size_t late = 0;
  size_t model_deadline = 0;
  size_t model_error = 0;
  size_t unwritten = 0;
  InteractionTextLoss loss;
  std::map<std::string, size_t> unreachable;
  size_t unreachable_total = 0;
  for (const auto* result : results) {
    late += result->late_answers;
    model_deadline += result->model_deadline_answers;
    model_error += result->model_error_answers;
    if (result->failed()) {
      ++failed;
      continue;
    }
    loss.missing += result->loss.missing;
    loss.duplicated += result->loss.duplicated;
    unwritten += result->keys_without_write;
    preedit_ms.insert(preedit_ms.end(), result->preedit_ms.begin(), result->preedit_ms.end());
    if (result->outcome.unreachable != InteractionUnreachable::None) {
      ++unreachable_total;
      ++unreachable[std::string(InteractionUnreachableName(result->outcome.unreachable))];
      continue;
    }
    const auto& counts = result->outcome.counts;
    sum.candidate_moves += counts.candidate_moves;
    sum.resizes += counts.resizes;
    sum.partial_commits += counts.partial_commits;
    sum.deletions += counts.deletions;
    sum.retypes += counts.retypes;
    totals.push_back(counts.Total());
    if (counts.Total() == 0) ++unedited;
    sentence_ms.push_back(result->sentence_ms);
  }
  json::Object reasons;
  for (const auto& [reason, count] : unreachable) reasons.emplace(reason, Count(count));
  return {
      {"sentences", Count(results.size())},
      {"failed", Count(failed)},
      {"committed", Count(totals.size())},
      {"unedited", Count(unedited)},
      {"unreachable", Count(unreachable_total)},
      {"unreachable_reasons", std::move(reasons)},
      {"corrections", CountsJson(sum)},
      {"corrections_median",
       totals.empty() ? json::Value(json::Null{}) : json::Value(InteractionMedian(totals))},
      {"sentence_ms_p50", PercentileJson(sentence_ms, 0.50)},
      {"sentence_ms_p95", PercentileJson(sentence_ms, 0.95)},
      {"preedit_ms_p95", PercentileJson(preedit_ms, 0.95)},
      {"preedit_samples", Count(preedit_ms.size())},
      {"keys_without_write", Count(unwritten)},
      {"missing", Count(loss.missing)},
      {"duplicated", Count(loss.duplicated)},
      {"late_answers", Count(late)},
      {"model_deadline_answers", Count(model_deadline)},
      {"model_error_answers", Count(model_error)},
  };
}

json::Object CaseJson(const InteractionResult& result) {
  json::Array categories;
  for (const auto& category : result.item.category) categories.push_back(category);
  const auto expected = JoinSegments(result.item.segments, &InteractionSegment::surface);
  const auto reading = JoinSegments(result.item.segments, &InteractionSegment::reading);
  json::Array subgroups;
  for (const auto& group : InteractionSubgroups(expected, reading)) subgroups.push_back(group);
  json::Object row = {
      {"id", result.item.id},
      {"category", std::move(categories)},
      {"subgroups", std::move(subgroups)},
      {"expected", expected},
      {"reading", reading},
      {"late_answers", Count(result.late_answers)},
      {"model_deadline_answers", Count(result.model_deadline_answers)},
      {"model_error_answers", Count(result.model_error_answers)},
      {"status", result.failed()                                              ? "failed"
                 : result.outcome.unreachable == InteractionUnreachable::None ? "committed"
                                                                              : "unreachable"}};
  if (result.failed()) {
    row.emplace("failure",
                json::Object{{"kind", result.failure_kind}, {"detail", result.failure_detail}});
    return row;
  }
  json::Array preedit;
  for (const double value : result.preedit_ms) preedit.push_back(value);
  row.emplace("preedit_ms", std::move(preedit));
  row.emplace("keys_without_write", Count(result.keys_without_write));
  row.emplace("missing", Count(result.loss.missing));
  row.emplace("duplicated", Count(result.loss.duplicated));
  row.emplace("corrections", CountsJson(result.outcome.counts));
  if (result.outcome.unreachable == InteractionUnreachable::None) {
    row.emplace("sentence_ms", result.sentence_ms);
  } else {
    row.emplace("unreachable_reason",
                std::string(InteractionUnreachableName(result.outcome.unreachable)));
  }
  return row;
}

}  // namespace

json::Object BuildInteractionReport(const std::vector<InteractionResult>& results,
                                    const InteractionDeadlines& deadlines, json::Object config,
                                    bool key_state_guard_failed) {
  json::Array cases;
  json::Array failures;
  std::vector<const InteractionResult*> all;
  std::map<std::string, std::vector<const InteractionResult*>> by_category;
  std::map<std::string, std::vector<const InteractionResult*>> by_subgroup;
  for (const auto& result : results) {
    all.push_back(&result);
    by_category[result.item.category.front()].push_back(&result);
    for (const auto& group :
         InteractionSubgroups(JoinSegments(result.item.segments, &InteractionSegment::surface),
                              JoinSegments(result.item.segments, &InteractionSegment::reading)))
      by_subgroup[group].push_back(&result);
    cases.push_back(CaseJson(result));
    if (result.failed())
      failures.push_back(json::Object{{"id", result.item.id},
                                      {"kind", result.failure_kind},
                                      {"detail", result.failure_detail}});
  }
  const auto groups = [](const auto& map) {
    json::Object object;
    for (const auto& [name, members] : map) object.emplace(name, GroupJson(members));
    return object;
  };
  return {
      {"version", 1},
      {"policy_version", std::string(kInteractionPolicyVersion)},
      {"config", std::move(config)},
      // 0 is no deadline. late_answers counts the answers over the product's.
      {"deadlines", json::Object{{"window_ms", static_cast<uint64_t>(deadlines.window_ms)},
                                 {"per_key_ms", static_cast<uint64_t>(deadlines.per_key_ms)},
                                 {"product_window_ms", kProductWindowDeadlineMs}}},
      {"summary", GroupJson(all)},
      {"by_category", groups(by_category)},
      {"by_subgroup", groups(by_subgroup)},
      {"cases", std::move(cases)},
      {"failures", std::move(failures)},
      {"key_state_guard_failed", key_state_guard_failed},
  };
}

}  // namespace azookey::tsf::test
