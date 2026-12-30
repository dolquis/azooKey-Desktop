#include "azookey/host/InferenceEngine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <set>
#include <utility>

#include "azookey/core/BatchConversionChunker.h"
#include "azookey/core/RomajiKanaConverter.h"
#include "azookey/core/SymbolRewriter.h"
#include "azookey/core/ThreadStackGuarantee.h"
#include "azookey/core/Utf8.h"
#include "azookey/correction/TypoCorrectionEngine.h"
#include "azookey/host/BackendSelector.h"
#include "azookey/host/DictionaryCandidateProvider.h"
#include "azookey/host/LatticeQueryDefaults.h"
#include "azookey/host/TypoCorrectionPolicy.h"
#include "azookey/host/UserDataPaths.h"
#include "azookey/host/ZenzaiModelConverter.h"
#include "azookey/ipc/Limits.h"
#include "azookey/ipc/TraceId.h"
#include "azookey/learning/ContextHash.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/FileLock.h"
#include "azookey/learning/PersistenceDiagnostics.h"
#include "azookey/logging/Phase.h"
#include "azookey/reranker/FeatureExtractor.h"

namespace azookey::host {

namespace {
// A surface written only in kana is its own reading. Katakana folds to
// hiragana; anything else (kanji, ASCII, punctuation) yields empty.
std::string KanaSurfaceReading(std::string_view surface) {
  std::string reading;
  size_t offset = 0;
  char32_t cp = 0;
  while (offset < surface.size()) {
    if (!core::DecodeNextUtf8(surface, offset, cp)) return {};
    if (cp >= 0x30a1 && cp <= 0x30f6) {
      cp -= 0x60;
    } else if (!(cp >= 0x3041 && cp <= 0x3096) && cp != 0x30fc) {
      return {};
    }
    core::AppendUtf8(reading, cp);
  }
  return reading;
}

constexpr const char* kLearningSaveError = "failed to save learning store";
constexpr const char* kUserDictionaryLoadError = "failed to load user dictionary";
constexpr const char* kUserDictionaryLockError = "failed to lock user dictionary";
constexpr const char* kUserDictionarySaveError = "failed to save user dictionary";
constexpr const char* kUserDictionaryBusyError = "user dictionary busy";
// Backend diagnostics may contain a path, prompt, or candidate text. Only known
// model runtime identifiers may leave the engine through Health or QueryDiagnostics.
std::optional<std::string> SafeModelRuntimeError(const std::optional<std::string>& error) {
  if (!error) return std::nullopt;
  if (*error == "zenzai-degraded:empty-generation" ||
      *error == "zenzai-degraded:invalid-utf8-surface" || *error == "nll-scorer:budget_exceeded" ||
      *error == "nll-scorer:infer_error") {
    return error;
  }
  return "model runtime failed";
}
constexpr auto kModelConversionBudget = std::chrono::milliseconds(600);
constexpr size_t kPredictionDisplayLimit = 5;
// docs/lattice-conversion-spec.md section 3: the budget of a lattice built after the model fell
// back (the 32 code point p95 of section 9), N, and the debug_info of its candidates.
constexpr auto kLatticeFallbackBudget = std::chrono::milliseconds(15);
constexpr std::string_view kLatticeDebugPrefix = "lattice;rank=";
// Stage 2 (section 3.3, DEV-2102): the debug_info of its candidates, and the step between ranks
// in its band.
constexpr std::string_view kLatticeModelDebugPrefix = "lattice-model;rank=";
constexpr double kLatticeModelBandStep = 0.01;
// docs/user-dictionary-pos-spec.md section 5.2: T, how far above the best path of any kind the
// best path through a conjugating user dictionary word may cost (half of P_unk's initial value;
// the Human Gate DEV-2139 revisits it), and the debug_info of its candidate (section 5.3).
constexpr int32_t kUserWordPathThreshold = 10000;
constexpr std::string_view kUserWordPathDebug = "lattice-user";

// The request's candidate limit under EngineConfig::max_candidates; 0 is no limit.
uint32_t EffectiveMaxCandidates(uint32_t configured, uint32_t requested) {
  return configured == 0  ? requested
         : requested == 0 ? configured
                          : std::min(requested, configured);
}

// N of lattice-conversion-spec section 3.5.
size_t LatticePathCount(uint32_t effective_max_candidates, bool live) {
  if (live) return 1;
  return effective_max_candidates == 0
             ? kLatticeMaxPaths
             : (std::min)(kLatticeMaxPaths, static_cast<size_t>(effective_max_candidates));
}

// Code points of `utf8`; nullopt when it is not valid UTF-8.
std::optional<uint32_t> CountCodepoints(std::string_view utf8) {
  uint32_t count = 0;
  for (size_t offset = 0; offset < utf8.size(); ++count) {
    char32_t codepoint = 0;
    if (!core::DecodeNextUtf8(utf8, offset, codepoint)) return std::nullopt;
  }
  return count;
}

// The app of every LearningStore row the engine writes: none, whatever the request names and
// typoCorrection.recordAppName says. No scorer reads the rows of an app apart, while a rejection
// would miss the row of another app and each app would take rows of the store's limit
// (user-learning-enhancement-spec section 4.4). The typo store alone keeps the name.
constexpr const char* kNoLearningApp = "";

// The app name a typo event keeps for the process name of a request, normalized as the learning
// store does, and the one its app bonus is compared under (typo-correction-learning-spec section
// 12.9). Empty for a name the typo store refuses (over 260 bytes or with a control character, the
// checks of TypoLearningStore::RecordPatternEvent), so that the event itself is still recorded.
std::string TypoEventAppName(std::string_view process_name) {
  constexpr size_t kMaxStoredAppNameBytes = 260;
  auto normalized = learning::NormalizeLearningAppName(process_name);
  const bool storable = normalized.size() <= kMaxStoredAppNameBytes &&
                        std::none_of(normalized.begin(), normalized.end(), [](char ch) {
                          return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f;
                        });
  return storable ? normalized : std::string();
}

// Whether a request gets stage 1's N-best (lattice-conversion-spec section 3.2). `model_answered`
// is a request the model converter answered without falling back; stage 2 (section 3.3) is
// decided apart from this.
bool LatticeApplies(const LatticeConfig& config, bool model_answered) {
  return config.enabled && !model_answered;
}

// Stage 2 (section 3.3): whether NLL rerank scored the candidate (its nll= tag,
// neural-reranker-nll-spec section B4.2).
bool NllScored(const core::Candidate& candidate) {
  const std::string_view info = candidate.debug_info;
  for (size_t start = 0; start <= info.size();) {
    const auto end = info.find(';', start);
    if (info.substr(start, end == std::string_view::npos ? end : end - start).starts_with("nll="))
      return true;
    if (end == std::string_view::npos) break;
    start = end + 1;
  }
  return false;
}

void LogTracePhase(logging::RuntimeLogger* logger, const InferenceTelemetry* telemetry,
                   logging::Phase phase, std::chrono::steady_clock::time_point start,
                   std::string_view result, std::string_view backend = {}, bool neural = false) {
  if (!logger || !logger->enabled() || !telemetry || !ipc::IsValidTraceId(telemetry->trace_id))
    return;
  const double latency_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  if (neural) {
    logger->Log(logging::RuntimeLogLevel::Info, "trace_phase",
                {{"trace_id", logging::RuntimeLogSafeText(std::string(telemetry->trace_id))},
                 {"request_id", telemetry->request_id},
                 {"phase", logging::RuntimeLogSafeText(std::string(logging::PhaseName(phase)))},
                 {"latency_ms", latency_ms},
                 {"result", logging::RuntimeLogSafeText(std::string(result))},
                 {"engine", logging::RuntimeLogSafeText("llama_cpp")},
                 {"backend", logging::RuntimeLogSafeText(std::string(backend))}});
  } else if (backend.empty()) {
    logger->Log(logging::RuntimeLogLevel::Info, "trace_phase",
                {{"trace_id", logging::RuntimeLogSafeText(std::string(telemetry->trace_id))},
                 {"request_id", telemetry->request_id},
                 {"phase", logging::RuntimeLogSafeText(std::string(logging::PhaseName(phase)))},
                 {"latency_ms", latency_ms},
                 {"result", logging::RuntimeLogSafeText(std::string(result))}});
  } else {
    logger->Log(logging::RuntimeLogLevel::Info, "trace_phase",
                {{"trace_id", logging::RuntimeLogSafeText(std::string(telemetry->trace_id))},
                 {"request_id", telemetry->request_id},
                 {"phase", logging::RuntimeLogSafeText(std::string(logging::PhaseName(phase)))},
                 {"latency_ms", latency_ms},
                 {"result", logging::RuntimeLogSafeText(std::string(result))},
                 {"backend", logging::RuntimeLogSafeText(std::string(backend))}});
  }
}

std::string_view TraceBackend(BackendKind backend) {
  switch (backend) {
    case BackendKind::Cpu:
      return "cpu";
    case BackendKind::Cuda:
      return "cuda";
    case BackendKind::Vulkan:
      return "vulkan";
  }
  return "cpu";
}
// Depth of the applied-observation ring (DEV-554). One engine is shared by every
// connection, so the ring has to cover the resend backlogs of all TIP instances
// at once, not just one: after a Host restart several TIPs replay in parallel,
// and a ring sized for a single backlog would evict one TIP's applied id before
// that TIP resends it, which is exactly the double-count the id exists to
// prevent. Derive it from the transport's own limits so the two stay in step.
constexpr size_t kMaxTrackedObservationIds =
    static_cast<size_t>(ipc::kMaxPipeInstances) * ipc::kMaxQueuedCommitObservations;

// docs/typo-correction-learning-spec.md section 5-2: the debug_info value the
// TIP looks for to render a suggested correction differently.
constexpr const char* kTypoCorrectionMark = "typo-correction";

// docs/auto-word-registration-spec.md section 4-3 shape filters, in UTF-8 code
// points.
constexpr size_t kMinMinedSurfaceLength = 2;
constexpr size_t kMaxMinedSurfaceLength = 20;

using core::TakeLastUtf8Codepoints;

std::vector<char32_t> DecodeUtf8Codepoints(std::string_view value) {
  std::vector<char32_t> codepoints;
  size_t offset = 0;
  char32_t codepoint = 0;
  while (offset < value.size()) {
    const size_t previous = offset;
    core::DecodeNextUtf8(value, offset, codepoint);
    codepoints.push_back(codepoint);
    // DecodeNextUtf8 consumes the offending byte on failure; stop if it ever
    // reports no progress so a malformed tail cannot spin here.
    if (offset == previous) break;
  }
  return codepoints;
}

bool IsKanaCodepoint(char32_t c) {
  // Hiragana and katakana blocks, which together cover the prolonged sound mark
  // and the voiced-sound marks a reading can legitimately contain.
  return (c >= 0x3041 && c <= 0x309F) || (c >= 0x30A0 && c <= 0x30FF);
}

bool IsDigitCodepoint(char32_t c) {
  return (c >= U'0' && c <= U'9') || (c >= 0xFF10 && c <= 0xFF19);
}

bool IsAsciiAlphaCodepoint(char32_t c) {
  return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z');
}

// A code point that can carry lexical meaning, as opposed to punctuation or a
// symbol. Used to reject surfaces made only of marks.
bool IsWordCodepoint(char32_t c) {
  return IsKanaCodepoint(c) || IsAsciiAlphaCodepoint(c) ||
         (c >= 0x3400 && c <= 0x4DBF) ||  // CJK extension A
         (c >= 0x4E00 && c <= 0x9FFF) ||  // CJK unified ideographs
         (c >= 0xF900 && c <= 0xFAFF) ||  // CJK compatibility ideographs
         (c >= 0x20000 && c <= 0x2FA1F);  // CJK extensions B and beyond
}

core::ConversionContext BuildContext(
    const std::string& kana, const std::string& context, const std::atomic<bool>* cancel = nullptr,
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt,
    uint32_t max_candidates = 0, bool live = false, const std::string& instruction_profile = {}) {
  core::ConversionContext conversion_context;
  conversion_context.preceding_text = context;
  conversion_context.preedit_text = kana;
  conversion_context.cancel = cancel;
  conversion_context.deadline = deadline;
  conversion_context.max_candidates = max_candidates;
  conversion_context.live = live;
  conversion_context.instruction_profile = instruction_profile;
  return conversion_context;
}

bool PreferMergedCandidate(const core::Candidate& candidate, const core::Candidate& existing) {
  const bool candidate_is_user = candidate.source == core::CandidateSource::UserDictionary;
  const bool existing_is_user = existing.source == core::CandidateSource::UserDictionary;
  if (candidate_is_user != existing_is_user) {
    return candidate_is_user;
  }
  return candidate.score > existing.score;
}

void AppendDebugTag(std::string& debug_info, const std::string& tag) {
  if (debug_info.empty()) {
    debug_info = tag;
    return;
  }
  debug_info += ";" + tag;
}

void PreserveTechnicalTag(core::Candidate& winner, const core::Candidate& other) {
  if (other.tag == core::CandidateTag::Technical &&
      (winner.tag == core::CandidateTag::None || winner.tag == core::CandidateTag::English))
    winner.tag = core::CandidateTag::Technical;
}

void DedupMergedCandidates(std::vector<core::Candidate>& candidates) {
  std::vector<core::Candidate> deduped;
  deduped.reserve(candidates.size());
  for (auto& candidate : candidates) {
    auto existing = std::find_if(deduped.begin(), deduped.end(), [&](const auto& item) {
      return item.surface == candidate.surface;
    });
    if (existing == deduped.end()) {
      deduped.push_back(std::move(candidate));
      continue;
    }

    const bool replace = PreferMergedCandidate(candidate, *existing);
    if (replace) {
      PreserveTechnicalTag(candidate, *existing);
      core::PreserveRerankSignals(candidate, *existing);
      AppendDebugTag(candidate.debug_info, "dup:" + existing->debug_info);
      *existing = std::move(candidate);
    } else {
      PreserveTechnicalTag(*existing, candidate);
      core::PreserveRerankSignals(*existing, candidate);
      AppendDebugTag(existing->debug_info, "dup:" + candidate.debug_info);
    }
  }
  candidates = std::move(deduped);
}

void ApplyModelConfigFields(EngineConfig& target, const EngineConfig& source) {
  target.model_path = source.model_path;
  target.backend = source.backend;
  target.n_gpu_layers = source.n_gpu_layers;
  target.inference_threads = source.inference_threads;
}

}  // namespace

InferenceEngine::InferenceEngine(std::unique_ptr<core::IConverter> converter,
                                 learning::LearningStore* store, EngineConfig config,
                                 logging::RuntimeLogger* runtime_logger)
    : fallback_converter_(std::move(converter)),
      active_converter_(fallback_converter_),
      store_(store),
      reranker_(store),
      config_(std::move(config)),
      runtime_logger_(runtime_logger) {
  config_.tiny_reranker = reranker::ClampTinyRerankerConfig(std::move(config_.tiny_reranker));
  tiny_reranker_.SetConfig(config_.tiny_reranker);
  lattice_fallback_budget_ns_.store(
      std::chrono::duration_cast<std::chrono::nanoseconds>(kLatticeFallbackBudget).count(),
      std::memory_order_relaxed);
  ApplyDictionaryConfigLocked();
  if (store_) {
    learning_flush_thread_ = std::thread([this] {
      core::ReserveCurrentThreadStack();
      LearningFlushWorker();
    });
  }
}

InferenceEngine::~InferenceEngine() {
  WaitForModelPreload();
  std::thread flush_thread;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    learning_flush_stop_ = true;
    flush_thread = std::move(learning_flush_thread_);
  }
  learning_flush_cv_.notify_all();
  if (flush_thread.joinable()) flush_thread.join();
  // Give a transient save failure two bounded retries before shutdown ends.
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (SaveLearningStore(learning::kTransientFileRetryBudget)) break;
    if (attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // The typo store's unsaved observations get the same bounded retries.
  for (int attempt = 0; attempt < 3; ++attempt) {
    {
      std::lock_guard<std::mutex> lock(typo_store_mutex_);
      if (SaveTypoStoreLocked()) break;
    }
    if (attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // M60: the English channel saves on every commit; a save that failed then
  // gets the same bounded retries here, and so does one of the new words.
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (SaveEnglishStore(learning::kTransientFileRetryBudget)) break;
    if (attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  for (int attempt = 0; attempt < 3; ++attempt) {
    // A store that was not read refuses every save.
    if (SaveAutoWordStore() || auto_word_store_->save_blocked()) break;
    if (attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

void InferenceEngine::SetUserDictionary(learning::UserDictionary* dict) {
  std::lock_guard history_lock(learning_history_mutex_);
  // An edit in flight publishes into the dictionary it copied.
  std::lock_guard writer_lock(user_dict_writer_mutex_);
  std::lock_guard<std::mutex> lock(state_mutex_);
  user_dict_ = dict;
  RefreshDictionaryLocked();
}

void InferenceEngine::SetTypoStore(learning::TypoLearningStore* store) {
  std::lock_guard history_lock(learning_history_mutex_);
  // The outgoing store keeps what it observed: save it before letting go.
  {
    std::lock_guard<std::mutex> typo_lock(typo_store_mutex_);
    (void)SaveTypoStoreLocked();
  }
  std::scoped_lock lock(state_mutex_, typo_store_mutex_);
  ClearTypoLearningLocked();
  typo_store_ = store;
  if (store) store->SetWritesSuspended(typo_writes_suspended_);
  typo_learning_cache_.Drop();
  typo_unsaved_observations_ = 0;
  typo_last_observation_epoch_sec_ = 0;
  last_successful_typo_save_steady_.reset();
  typo_flush_due_steady_.reset();
}

void InferenceEngine::SetTypoWritesSuspended(bool suspended) {
  bool pending = false;
  {
    std::scoped_lock lock(state_mutex_, typo_store_mutex_);
    if (suspended) ClearTypoLearningLocked();
    typo_writes_suspended_ = suspended;
    if (typo_store_) typo_store_->SetWritesSuspended(suspended);
    pending = TypoSavePendingLocked();
  }
  if (pending) ScheduleTypoFlush();
}

void InferenceEngine::SetAutoWordStore(learning::AutoWordStore* store) {
  std::lock_guard history_lock(learning_history_mutex_);
  std::lock_guard<std::mutex> lock(state_mutex_);
  auto_word_store_ = store;
}

void InferenceEngine::SetEnglishLearningStore(learning::LearningStore* store) {
  std::lock_guard save_turn(english_save_mutex_);
  std::lock_guard history_lock(learning_history_mutex_);
  std::lock_guard<std::mutex> lock(english_mutex_);
  english_store_ = store;
  std::lock_guard<std::mutex> cache_lock(english_suppressed_cache_mutex_);
  english_suppressed_cache_.clear();
}

std::shared_ptr<EnglishDictionaryStore> InferenceEngine::EnglishDictionaryFor(
    const std::string& utf8_path) {
  const auto path = ExpandLocalAppDataPrefix(utf8_path);
  if (!path) return nullptr;
  std::lock_guard<std::mutex> lock(english_dictionary_mutex_);
  // DEV-1740 (section 4.5): the default path without the user's TSV or .bin
  // reads the TSV the MSI installed; the user's files win as soon as they
  // appear.
  std::optional<EnglishDictionaryPaths> bundled;
  if (utf8_path == default_english_dictionary_path_ && !bundled_english_dictionary_.empty()) {
    // Only files known to be absent count: an error (access denied) keeps the
    // user's path.
    const auto absent = [](const std::filesystem::path& file) {
      std::error_code ec;
      return !std::filesystem::exists(file, ec) && !ec;
    };
    std::error_code ec;
    const auto own = EnglishDictionaryPaths::From(*path);
    if (absent(own.tsv) && absent(own.base) &&
        std::filesystem::is_regular_file(bundled_english_dictionary_, ec)) {
      bundled = EnglishDictionaryPaths::Bundled(*path, bundled_english_dictionary_);
      // Its .bin is a cache: without the folder the TSV is read into memory.
      std::filesystem::create_directories(path->parent_path(), ec);
    }
  }
  const auto key = bundled ? bundled->base : *path;
  if (english_dictionary_ && english_dictionary_path_ == key) return english_dictionary_;
  // A missing, unreadable or unparseable dictionary leaves only the baseline
  // forms (section 4.2: s_dict stays 0). The store reloads on its own when the
  // TSV, the .bin or the overlay changes.
  auto listener =
      [this](const EnglishDictionaryLoadReport& report) {
        if (!runtime_logger_) return;
        // Counts only: never the dictionary's words or its path (section 4.4).
        runtime_logger_->Log(report.ok && report.stats.skipped_lines == 0 && !report.stats.truncated
                                 ? logging::RuntimeLogLevel::Info
                                 : logging::RuntimeLogLevel::Warn,
                             "english_dictionary_load",
                             {{"result", logging::RuntimeLogSafeText(report.ok ? "ok" : "error")},
                              {"source", logging::RuntimeLogSafeText(report.source)},
                              {"entries", static_cast<uint64_t>(report.entries)},
                              {"skipped_lines", static_cast<uint64_t>(report.stats.skipped_lines)},
                              {"truncated", report.stats.truncated}});
      };
  english_dictionary_ = bundled ? std::make_shared<EnglishDictionaryStore>(*bundled, listener)
                                : std::make_shared<EnglishDictionaryStore>(*path, listener);
  english_dictionary_path_ = key;
  return english_dictionary_;
}

void InferenceEngine::SetBundledEnglishDictionaryForTests(std::filesystem::path bundled_tsv,
                                                          std::string default_path) {
  std::lock_guard<std::mutex> lock(english_dictionary_mutex_);
  bundled_english_dictionary_ = std::move(bundled_tsv);
  default_english_dictionary_path_ = std::move(default_path);
  english_dictionary_.reset();
  english_dictionary_path_.clear();
}

std::vector<std::shared_ptr<EnglishDictionaryStore>> InferenceEngine::EnglishDictionariesToErase(
    const std::string& utf8_path) {
  std::vector<std::shared_ptr<EnglishDictionaryStore>> stores;
  const auto active = EnglishDictionaryFor(utf8_path);
  if (active) stores.push_back(active);
  std::filesystem::path bundled_tsv;
  {
    std::lock_guard<std::mutex> lock(english_dictionary_mutex_);
    if (utf8_path != default_english_dictionary_path_) return stores;
    bundled_tsv = bundled_english_dictionary_;
  }
  const auto path = ExpandLocalAppDataPrefix(utf8_path);
  if (!path || bundled_tsv.empty()) return stores;
  // DEV-1740 (section 4.5): with the default path, runtime additions may sit
  // in the user's files and in english-words.bundled.* alike; the side not in
  // use is reached when it holds any (or cannot be checked).
  for (auto& paths :
       {EnglishDictionaryPaths::From(*path), EnglishDictionaryPaths::Bundled(*path, bundled_tsv)}) {
    if (active && active->paths().base == paths.base) continue;
    const auto present = [](const std::filesystem::path& file) {
      std::error_code ec;
      return std::filesystem::exists(file, ec) || ec;
    };
    if (!present(paths.journal) && !present(paths.overlay)) continue;
    stores.push_back(std::make_shared<EnglishDictionaryStore>(paths));
  }
  return stores;
}

bool InferenceEngine::SaveEnglishStore(std::chrono::milliseconds retry_budget) {
  std::lock_guard save_turn(english_save_mutex_);
  std::optional<learning::LearningStore> copy;
  bool saved = false;
  try {
    {
      std::lock_guard<std::mutex> lock(english_mutex_);
      if (learning_saves_held_ || !english_store_ || !english_store_->dirty()) return true;
      copy.emplace(*english_store_);
      english_store_->BeginSaveOfCopy();
    }
    saved = copy->Save(retry_budget);
  } catch (...) {
    // A failed save like any other: reported below, and tried again.
    saved = false;
  }
  if (copy) {
    std::lock_guard<std::mutex> lock(english_mutex_);
    english_store_->EndSaveOfCopy(saved);
  }
  if (!saved && runtime_logger_)
    runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "english_learning_save_failed", {});
  return saved;
}

bool InferenceEngine::SaveAutoWords(learning::AutoWordStore& store) {
  if (learning_saves_held_) return true;
  bool saved = false;
  try {
    saved = store.SaveUnsaved();
  } catch (...) {
    saved = false;
  }
  if (!saved && runtime_logger_)
    runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "auto_word_store_save_failed", {});
  return saved;
}

bool InferenceEngine::SaveAutoWordStore() {
  learning::AutoWordStore* store = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    store = auto_word_store_;
  }
  return !store || SaveAutoWords(*store);
}

EnglishCandidates InferenceEngine::QueryEnglishCandidates(const std::string& raw_romaji,
                                                          uint64_t now_epoch_sec) {
  EnglishCandidateConfig english;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    english = config_.english;
  }
  const auto dictionary =
      english.dictionary_enabled ? EnglishDictionaryFor(english.dictionary_path) : nullptr;
  std::vector<std::string> learned;
  {
    // The channel may be locked for a record or for the copy of a save; rather
    // than stall the candidate window, offer the candidates without the
    // learned surfaces this once.
    std::unique_lock<std::mutex> lock(english_mutex_, std::try_to_lock);
    if (lock.owns_lock() && english_store_) {
      // LookupPrefix ranks the whole prefix subtree; ask for enough that
      // longer learned words (th -> this, that ...) cannot crowd out exact
      // matches, then keep at most kMaxLearnedEnglish of those.
      constexpr size_t kPrefixWindow = 256;
      constexpr size_t kMaxLearnedEnglish = 8;
      const auto key = EnglishLookupKey(raw_romaji);
      for (auto& match :
           english_store_->LookupPrefix(key, kPrefixWindow, 0.0, now_epoch_sec).matches) {
        if (match.reading != key) continue;
        learned.push_back(std::move(match.surface));
        if (learned.size() == kMaxLearnedEnglish) break;
      }
    }
  }
  if (!dictionary) return BuildEnglishCandidates(raw_romaji, english, nullptr, learned);
  // Section 4.7: the store retries a read that crossed a compaction.
  return dictionary->Read([&](const EnglishDictionary* snapshot) {
    return BuildEnglishCandidates(raw_romaji, english, snapshot, learned);
  });
}

std::vector<EnglishDictionaryEntry> InferenceEngine::LookupEnglishDictionary(
    std::string_view lower_key) {
  EnglishCandidateConfig english;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    english = config_.english;
  }
  if (!english.dictionary_enabled) return {};
  const auto dictionary = EnglishDictionaryFor(english.dictionary_path);
  return dictionary ? dictionary->Lookup(lower_key) : std::vector<EnglishDictionaryEntry>{};
}

void InferenceEngine::WithEnglishDictionary(
    const std::function<void(const EnglishDictionary*)>& compute) {
  // The lock order of LookupEnglishDictionary: the config under state_mutex_,
  // released before the dictionary cache lock and the store's own read.
  EnglishCandidateConfig english;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    english = config_.english;
  }
  const auto dictionary =
      english.dictionary_enabled ? EnglishDictionaryFor(english.dictionary_path) : nullptr;
  if (!dictionary) {
    compute(nullptr);
    return;
  }
  dictionary->Read([&](const EnglishDictionary* snapshot) {
    compute(snapshot);
    return 0;
  });
}

namespace {

bool HasAsciiUpper(std::string_view text) {
  return std::any_of(text.begin(), text.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}

// M63-B section 11: English committed under a raw romaji typed without
// capitals lifts the key's negative observation; one with a capital, which the
// user cased on purpose, leaves it.
std::vector<std::string> ReleasedEnglishKeys(const std::vector<std::string>& readings) {
  std::vector<std::string> keys;
  for (const auto& reading : readings)
    if (!reading.empty() && !HasAsciiUpper(reading)) keys.push_back(EnglishLookupKey(reading));
  return keys;
}

}  // namespace

bool InferenceEngine::CommitEnglishObservation(const std::string& raw_romaji,
                                               const std::string& surface, uint64_t now_epoch_sec,
                                               const std::string& observation_id,
                                               const Dispatcher* connection,
                                               PendingLearningSave* save) {
  PendingLearningSave own_save;
  std::lock_guard history_lock(learning_history_mutex_);
  {
    // Without an English store the id must not be consumed: a later resend
    // after the store is attached still has to be recorded.
    std::scoped_lock lock(english_mutex_, state_mutex_);
    if (!english_store_) {
      if (!applied_observation_id_set_.contains(observation_id))
        (void)BeginTypoCommitLocked(connection, observation_id);
      return false;
    }
  }
  double alpha = 0.0;
  size_t max_records = 0;
  double min_weight = 0.0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!NoteObservationIdLocked(observation_id)) return false;
    (void)BeginTypoCommitLocked(connection, observation_id);
    alpha = config_.learning_alpha;
    max_records = config_.learning_max_records;
    min_weight = config_.learning_min_weight;
  }
  std::lock_guard<std::mutex> lock(english_mutex_);
  if (!english_store_) return false;
  // Section 5: keyed by the lowercased raw romaji, so "Apple" and "apple"
  // typed later find the same record.
  english_store_->Observe(EnglishLookupKey(raw_romaji), surface, alpha, now_epoch_sec);
  // M63-B section 11: English typed without capitals lifts the key's negative
  // observation.
  ApplyEnglishNegativesLocked({}, ReleasedEnglishKeys({raw_romaji}), now_epoch_sec, 0, 0.0);
  english_store_->Prune(max_records, min_weight, now_epoch_sec);
  // The prune may have dropped negative observations.
  ClearEnglishSuppressedCache();
  // English commits are rare; save after this one rather than joining the kana
  // store's burst scheduling. A failed save stays dirty and is retried by the
  // next save, an explicit flush and the shutdown.
  NoteEnglishChange(save ? *save : own_save);
  return true;
}

bool InferenceEngine::IsEnglishSuppressed(std::string_view lower_key) {
  const std::string key(lower_key);
  // english_mutex_ may be held for a record or for the copy of a save; this
  // runs on every keystroke, so it does not wait for that and answers as the
  // last lookup or record of the key did.
  std::unique_lock<std::mutex> lock(english_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    std::lock_guard<std::mutex> cache_lock(english_suppressed_cache_mutex_);
    return english_suppressed_cache_.count(key) > 0;
  }
  const auto* rows =
      english_store_ ? english_store_->Rows(EnglishNegativeObservationReading(key), key) : nullptr;
  const bool suppressed = rows && std::any_of(rows->begin(), rows->end(), [](const auto& row) {
                            return row.second.reject_count > 0;
                          });
  std::lock_guard<std::mutex> cache_lock(english_suppressed_cache_mutex_);
  if (suppressed)
    english_suppressed_cache_.insert(key);
  else
    english_suppressed_cache_.erase(key);
  return suppressed;
}

std::vector<std::string> InferenceEngine::RejectedEnglishKeys(
    const std::vector<ipc::CandidateField>& shown, std::string_view chosen_surface) {
  std::vector<std::string> keys;
  for (const auto& candidate : shown) {
    // Section 11: only the Host's M63 candidates carry segments; an M60 English
    // candidate the user passed over is no negative observation.
    if (candidate.segments.empty() || !IsEnglishObservation(candidate.reading, candidate.tag) ||
        HasAsciiUpper(candidate.reading))
      continue;
    const auto key = EnglishLookupKey(candidate.reading);
    if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
    // The same word chosen from another source (a technical term, the user
    // dictionary) is English all the same.
    if (EnglishLookupKey(chosen_surface) == key) continue;
    // Section 8.1 (ii): letters left after the romaji table, and a dictionary
    // word. A word that reads as kana was never sure, so passing it over says
    // nothing.
    const auto kana = core::RomajiKanaConverter::ConvertForCommit(key);
    if (!std::any_of(kana.begin(), kana.end(), [](char c) { return c >= 'a' && c <= 'z'; }))
      continue;
    if (LookupEnglishDictionary(key).empty()) continue;
    keys.push_back(key);
  }
  return keys;
}

void InferenceEngine::ApplyEnglishNegativesLocked(const std::vector<std::string>& rejected,
                                                  const std::vector<std::string>& released,
                                                  uint64_t now_epoch_sec, size_t max_records,
                                                  double min_weight) {
  if (!english_store_) return;
  // Section 11: one row per key, overwritten (idempotent): weight 0, so it
  // never ranks a candidate, and one rejection, so the weight threshold keeps
  // it. Over max_records it is among the first rows to go.
  learning::LearningRecord negative;
  negative.reject_count = 1;
  negative.last_event = learning::LearningEventType::CorrectionReject;
  negative.last_updated_epoch_sec = now_epoch_sec;
  for (const auto& key : rejected)
    english_store_->Set(EnglishNegativeObservationReading(key), key, negative);
  for (const auto& key : released)
    (void)english_store_->Forget(EnglishNegativeObservationReading(key), key);
  if (!rejected.empty()) {
    english_store_->Prune(max_records, min_weight, now_epoch_sec);
    // The prune may have dropped other keys' negative observations.
    ClearEnglishSuppressedCache();
  }
  // What IsEnglishSuppressed answers while the channel is locked.
  std::lock_guard<std::mutex> cache_lock(english_suppressed_cache_mutex_);
  for (const auto& key : rejected) {
    const auto* rows = english_store_->Rows(EnglishNegativeObservationReading(key), key);
    if (rows) english_suppressed_cache_.insert(key);
  }
  for (const auto& key : released) english_suppressed_cache_.erase(key);
}

void InferenceEngine::ClearEnglishSuppressedCache() {
  std::lock_guard<std::mutex> cache_lock(english_suppressed_cache_mutex_);
  english_suppressed_cache_.clear();
}

void InferenceEngine::HoldEnglishLockForTests(const std::function<void()>& while_held) {
  std::lock_guard<std::mutex> lock(english_mutex_);
  while_held();
}

size_t InferenceEngine::RecordRejectedEnglish(const std::vector<ipc::CandidateField>& shown,
                                              const std::string& chosen_surface,
                                              uint64_t now_epoch_sec, PendingLearningSave* save) {
  // The dictionary lookups run before learning_history_mutex_, as the other
  // dictionary reads of the commit paths do.
  const auto rejected = RejectedEnglishKeys(shown, chosen_surface);
  if (rejected.empty()) return 0;
  PendingLearningSave own_save;
  std::lock_guard history_lock(learning_history_mutex_);
  size_t max_records = 0;
  double min_weight = 0.0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    max_records = config_.learning_max_records;
    min_weight = config_.learning_min_weight;
  }
  std::lock_guard<std::mutex> lock(english_mutex_);
  if (!english_store_) return 0;
  ApplyEnglishNegativesLocked(rejected, {}, now_epoch_sec, max_records, min_weight);
  NoteEnglishChange(save ? *save : own_save);
  return rejected.size();
}

namespace {

// Typed in Japanese mode as raw romaji: ASCII letters only (section 4.8).
bool IsAsciiLetterWord(const std::string& surface) {
  return !surface.empty() && std::all_of(surface.begin(), surface.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  });
}

// Whether any reading of surface is Confirmed. Takes only the store's short
// table lock.
bool HasConfirmedSurface(const learning::AutoWordStore& store, const std::string& surface) {
  const auto confirmed = store.ListByState(learning::AutoWordState::Confirmed);
  return std::any_of(confirmed.begin(), confirmed.end(),
                     [&](const auto& word) { return word.surface == surface; });
}

}  // namespace

bool InferenceEngine::RegisterConfirmedEnglishWord(const std::string& surface,
                                                   std::string_view source,
                                                   std::optional<uint64_t> epoch) {
  EnglishCandidateConfig english;
  learning::AutoWordStore* auto_words = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    english = config_.english;
    auto_words = auto_word_store_;
  }
  if (!english.dictionary_enabled || surface.size() < english.min_length) return false;
  if (!IsAsciiLetterWord(surface)) return false;
  const auto dictionary = EnglishDictionaryFor(english.dictionary_path);
  if (!dictionary) return false;
  // Already a dictionary word: an upsert with the synthetic frequency would
  // only lower its rank among the surfaces of its key.
  const auto key = EnglishLookupKey(surface);
  const bool present = dictionary->Read([&](const EnglishDictionary* snapshot) {
    if (!snapshot) return false;
    const auto entries = snapshot->Lookup(key);
    return std::any_of(entries.begin(), entries.end(),
                       [&](const auto& entry) { return entry.surface == surface; });
  });
  if (present) return false;
  // The lowest frequency, so the word never outranks a dictionary surface of
  // the same key (section 4.3).
  constexpr uint32_t kConfirmedEnglishFrequency = 1;
  // Asked under the dictionary's update mutex, which the reset's erasure
  // takes after raising the epoch and a retract takes after the rejection is
  // saved: an upsert either lands before them or is cancelled (DEV-1600,
  // DEV-1596).
  const auto still_current = [&] {
    if (!epoch) return true;
    if (english_registration_epoch_.load() != *epoch) return false;
    return !auto_words || HasConfirmedSurface(*auto_words, surface);
  };
  const auto outcome = dictionary->Upsert(surface, kConfirmedEnglishFrequency, 0, still_current);
  if (!runtime_logger_) return true;
  // Never the word itself.
  runtime_logger_->Log(
      outcome.result == EnglishWriteResult::Persisted ||
              outcome.result == EnglishWriteResult::Cancelled
          ? logging::RuntimeLogLevel::Info
          : logging::RuntimeLogLevel::Warn,
      "english_dictionary_upsert",
      {{"source", logging::RuntimeLogSafeText(std::string(source))},
       {"result", logging::RuntimeLogSafeText(EnglishWriteResultName(outcome.result))}});
  return true;
}

bool InferenceEngine::RetractRejectedEnglishWord(const std::string& surface,
                                                 std::string_view source) {
  // Not gated on inlineEnglishDictionary: a word added while it was on is
  // taken back even after it was turned off. Only ASCII letter words were
  // ever added.
  if (!IsAsciiLetterWord(surface)) return false;
  std::string path;
  learning::AutoWordStore* auto_words = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    path = config_.english.dictionary_path;
    auto_words = auto_word_store_;
  }
  if (path.empty()) return false;
  // The dictionary is keyed by surface alone: another reading still
  // Confirmed keeps the word. Asked under the update mutex, as the upsert
  // of a confirmation is, so neither overtakes the other.
  const auto still_rejected = [&] {
    return !auto_words || !HasConfirmedSurface(*auto_words, surface);
  };
  bool attempted = false;
  for (const auto& dictionary : EnglishDictionariesToErase(path)) {
    const auto result = dictionary->Retract(surface, still_rejected);
    if (runtime_logger_) {
      // Never the word itself.
      runtime_logger_->Log(
          result == EnglishRetractResult::Failed || result == EnglishRetractResult::MemoryOnly
              ? logging::RuntimeLogLevel::Warn
              : logging::RuntimeLogLevel::Info,
          "english_dictionary_retract",
          {{"source", logging::RuntimeLogSafeText(std::string(source))},
           {"result", logging::RuntimeLogSafeText(EnglishRetractResultName(result))}});
    }
    attempted = attempted || result != EnglishRetractResult::NotAdded;
  }
  return attempted;
}

void InferenceEngine::HoldLearningSaves() { learning_saves_held_ = true; }

void InferenceEngine::ReleaseLearningSaves() {
  if (!learning_saves_held_.exchange(false)) return;
  // A save that found them held has recorded its request once this lock is taken.
  { std::lock_guard<std::mutex> lock(state_mutex_); }
  learning_flush_cv_.notify_all();
}

size_t InferenceEngine::BackfillConfirmedEnglishWords(const std::function<bool()>& stop,
                                                      size_t max_writes) {
  // Read before the list: a reset after this point cancels every upsert below.
  const auto epoch = english_registration_epoch_.load();
  learning::AutoWordStore* store = nullptr;
  bool enabled = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    store = auto_word_store_;
    enabled = config_.english.dictionary_enabled;
  }
  if (!store || !enabled) return 0;
  // The store's own mutex covers the copy; no engine lock is held below, and
  // RegisterConfirmedEnglishWord skips the words already in the dictionary,
  // so a start after the first writes only what is still missing.
  const auto confirmed = store->ListByState(learning::AutoWordState::Confirmed);
  size_t attempted = 0;
  for (const auto& word : confirmed) {
    if (attempted >= max_writes || (stop && stop())) break;
    if (RegisterConfirmedEnglishWord(word.surface, "backfill", epoch)) ++attempted;
  }
  // DEV-1596: a retract whose journal rewrite failed left the upsert in the
  // journal, and rejecting the word again changes nothing to retry it. The
  // journal is read here without the lock only to pick candidates; Retract
  // decides under it.
  std::set<std::string> rejected;
  for (const auto& word : store->ListByState(learning::AutoWordState::Rejected)) {
    rejected.insert(word.surface);
  }
  std::string path;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    path = config_.english.dictionary_path;
  }
  std::vector<std::string> journaled;
  const auto dictionaries = rejected.empty() || path.empty()
                                ? std::vector<std::shared_ptr<EnglishDictionaryStore>>{}
                                : EnglishDictionariesToErase(path);
  for (const auto& dictionary : dictionaries) {
    const auto journal = LoadEnglishJournal(dictionary->paths().journal);
    std::set<std::pair<std::string, std::string>> seen;
    for (auto it = journal.contents.ops.rbegin(); it != journal.contents.ops.rend(); ++it) {
      if (!seen.insert({it->key, it->surface}).second) continue;
      if (it->kind == EnglishOverlayOpKind::Upsert && rejected.count(it->surface) > 0 &&
          std::find(journaled.begin(), journaled.end(), it->surface) == journaled.end()) {
        journaled.push_back(it->surface);
      }
    }
  }
  for (const auto& surface : journaled) {
    if (attempted >= max_writes || (stop && stop())) break;
    if (RetractRejectedEnglishWord(surface, "backfill")) ++attempted;
  }
  if (runtime_logger_) {
    runtime_logger_->Log(logging::RuntimeLogLevel::Info, "english_dictionary_backfill",
                         {{"confirmed", static_cast<uint64_t>(confirmed.size())},
                          {"attempted", static_cast<uint64_t>(attempted)}});
  }
  return attempted;
}

bool InferenceEngine::ResetEnglishRuntimeAdditions() {
  std::string path;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    path = config_.english.dictionary_path;
  }
  // Without a configured dictionary no runtime op was ever written. Not
  // gated on inlineEnglishDictionary: files written while it was on remain.
  if (path.empty()) return true;
  bool ok = true;
  for (const auto& dictionary : EnglishDictionariesToErase(path))
    ok = dictionary->ResetRuntimeAdditions() && ok;
  if (runtime_logger_) {
    runtime_logger_->Log(ok ? logging::RuntimeLogLevel::Info : logging::RuntimeLogLevel::Warn,
                         "english_dictionary_reset",
                         {{"result", logging::RuntimeLogSafeText(ok ? "ok" : "error")}});
  }
  return ok;
}

bool InferenceEngine::ObserveTypo(const std::string& wrong_reading,
                                  const std::string& correct_reading, uint64_t now_epoch_sec) {
  std::lock_guard history_lock(learning_history_mutex_);
  learning::TypoLearningStore* store = nullptr;
  size_t flush_every_n = 0;
  uint64_t flush_interval_sec = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    // "off" stops the learning too, not just the application: a user who turned
    // the feature off should not accumulate a correction table.
    if (!typo_store_ || config_.typo_correction_mode == "off") return false;
    store = typo_store_;
    flush_every_n = config_.learning_flush_every_n;
    flush_interval_sec = config_.learning_flush_interval_sec;
  }
  // The store keeps no lock of its own, so typo_store_mutex_ serializes it.
  // Taking it after state_mutex_ has been released keeps Save()'s disk write off
  // the mutex the query path takes several times per request; the two are never
  // held together, so there is no ordering hazard. learning_history_mutex_
  // keeps SetTypoStore from swapping `store` out meanwhile.
  bool pending = false;
  {
    std::lock_guard<std::mutex> typo_lock(typo_store_mutex_);
    if (!store->ObserveReadingPair(wrong_reading, correct_reading, now_epoch_sec)) return false;
    // The learning store's rules (user-learning-enhancement-spec section
    // 3.1.1): the first observation of a burst saves at once, then every
    // learning_flush_every_n observations, and the rest after
    // learning_flush_interval_sec through the flush worker.
    const auto observed_steady = std::chrono::steady_clock::now();
    const bool burst_start =
        typo_unsaved_observations_ == 0 && (!last_successful_typo_save_steady_.has_value() ||
                                            observed_steady - *last_successful_typo_save_steady_ >=
                                                std::chrono::seconds(flush_interval_sec));
    ++typo_unsaved_observations_;
    typo_last_observation_epoch_sec_ = now_epoch_sec;
    if (burst_start || flush_interval_sec == 0 ||
        (flush_every_n > 0 && typo_unsaved_observations_ >= flush_every_n)) {
      (void)SaveTypoStoreLocked();
    }
    pending = TypoSavePendingLocked();
  }
  if (pending) ScheduleTypoFlush();
  return true;
}

void InferenceEngine::RefreshDictionaryLocked() {
  if (indexed_user_dict_ == user_dict_ &&
      (!user_dict_ || indexed_user_revision_ == user_dict_->revision()))
    return;
  dictionaries_.SetUserWords(user_dict_ ? user_dict_->All() : std::vector<learning::UserWord>{});
  LogUserWordFormsLocked();
  indexed_user_dict_ = user_dict_;
  indexed_user_revision_ = user_dict_ ? user_dict_->revision() : 0;
}

bool InferenceEngine::LoadDictionaryLayer(learning::LayerId layer,
                                          const std::filesystem::path& path, bool verify) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  const bool loaded = dictionaries_.LoadStatic(layer, path, verify);
  LogLatticeConnectionsLocked(layer);
  return loaded;
}

std::vector<InferenceEngine::DictionaryLoadResult> InferenceEngine::LoadBundledDictionaryLayers(
    const std::filesystem::path& directory) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  std::vector<DictionaryLoadResult> results;
  for (const auto& [layer, name] :
       {std::pair{learning::LayerId::Base, "base_lexicon.azdic"},
        std::pair{learning::LayerId::Sudachi, "sudachi_lexicon.azdic"},
        std::pair{learning::LayerId::NamedEntity, "named_entity_lexicon.azdic"},
        std::pair{learning::LayerId::TechnicalTerms, "technical_terms_lexicon.azdic"}}) {
    const bool loaded = dictionaries_.LoadStatic(layer, directory / name);
    results.push_back({name, loaded, dictionaries_.LayerError(layer)});
  }
  if (config_.lattice.enabled) {
    // Not a layer: only the lattice reads it (lattice-conversion-spec section 8.2).
    const bool loaded = dictionaries_.LoadLatticeCore(directory / "lattice_core.azdic");
    results.push_back({"lattice_core.azdic", loaded, dictionaries_.LatticeError()});
    LogLatticeConnectionsLocked();
    // The user dictionary's forms were built again against it (user-dictionary-pos-spec 4.6).
    LogUserWordFormsLocked();
  }
  return results;
}

void InferenceEngine::LogLatticeConnectionsLocked(std::optional<learning::LayerId> only) const {
  if (!runtime_logger_ || !dictionaries_.IsLatticeAvailable()) return;
  for (const auto& [layer, name] :
       {std::pair{learning::LayerId::Base, "base_lexicon"},
        std::pair{learning::LayerId::Sudachi, "sudachi_lexicon"},
        std::pair{learning::LayerId::Neologd, "neologd_lexicon"},
        std::pair{learning::LayerId::NamedEntity, "named_entity_lexicon"},
        std::pair{learning::LayerId::TechnicalTerms, "technical_terms_lexicon"}}) {
    if (only && layer != *only) continue;
    // The layer's words take the default ids instead (spec sections 3.6 and 8.3).
    if (!dictionaries_.LatticeConnectionError(layer).empty())
      runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "lattice_connections",
                           {{"layer", logging::RuntimeLogSafeText(name)},
                            {"result", logging::RuntimeLogSafeText("unused")}});
  }
}

std::vector<core::Candidate> InferenceEngine::LatticeCandidatesLocked(
    const std::string& kana, const std::string& remaining_reading, size_t max_paths,
    size_t alternative_paths, const std::atomic<bool>* cancel,
    std::optional<std::chrono::steady_clock::time_point> deadline,
    core::LatticeStatus& status) const {
  core::LatticeQuery query;
  query.max_paths = max_paths;
  query.alternative_paths = alternative_paths;
  query.limits.cancel = cancel;
  query.limits.deadline = deadline;
  // segment-editing-spec section 5.3: a first segment's request searches the first segment and
  // the remaining reading together, with a word boundary at the first segment's end e, and its
  // candidates are the surfaces before e (lattice-conversion-spec section 7.3). Over 64 code
  // points together, the first segment alone. NormalizeReading maps code points one to one, so
  // e counts the first segment's code points.
  std::string reading = kana;
  const auto head_length = CountCodepoints(kana);
  const auto rest_length = CountCodepoints(remaining_reading);
  if (!remaining_reading.empty() && head_length && rest_length && *head_length > 0 &&
      *head_length + *rest_length <= core::kMaxLatticeReading) {
    reading += remaining_reading;
    query.constraints.word_boundaries = {*head_length};
    query.head_only = true;
  }
  const auto result = dictionaries_.ConvertLattice(
      reading, query, config_.dictionary.auto_words_enabled ? auto_word_store_ : nullptr);
  status = result.status;
  std::vector<core::Candidate> candidates;
  const double scale = dictionaries_.LatticeScoreScale();
  if (result.paths.empty() || !(scale > 0)) return candidates;
  // Section 3.4: rank i scores 1 - min(0.9, (cost_i - cost_1) / C), within [0.1, 1.0].
  const int32_t best = result.paths.front().cost;
  for (size_t i = 0; i < result.paths.size(); ++i) {
    core::Candidate candidate;
    candidate.surface = result.paths[i].Surface();
    candidate.reading = kana;
    // 1.0 - 0.9 rounds below 0.1 in binary floating point; the band's floor holds exactly.
    candidate.score = (std::max)(
        0.1, 1.0 - (std::min)(0.9, static_cast<double>(result.paths[i].cost - best) / scale));
    candidate.source = core::CandidateSource::SystemDictionary;
    candidate.debug_info = std::string(kLatticeDebugPrefix) + std::to_string(i + 1);
    candidate.rerank_signals.lattice_segment_count = result.paths[i].segments.size();
    candidates.push_back(std::move(candidate));
  }
  return candidates;
}

std::optional<core::Candidate> InferenceEngine::UserWordPathLocked(
    const std::string& kana, double model_best, const std::atomic<bool>* cancel,
    std::chrono::steady_clock::time_point deadline) const {
  core::LatticeQuery query;
  query.max_paths = 1;
  query.marked_only = true;
  query.limits.cancel = cancel;
  query.limits.deadline = deadline;
  const auto result = dictionaries_.ConvertLattice(
      kana, query, config_.dictionary.auto_words_enabled ? auto_word_store_ : nullptr);
  // Section 5.4: nothing without a marked path or before the forward pass ended (best_cost is
  // set once it has), nor when the path costs more than T above the best path of any kind.
  if (result.paths.empty() || !result.best_cost ||
      int64_t{result.paths.front().cost} - *result.best_cost > kUserWordPathThreshold)
    return std::nullopt;
  // Section 5.3: just below the model's first candidate, as a system dictionary candidate so
  // DedupMergedCandidates keeps the higher score of a duplicate surface.
  core::Candidate candidate;
  candidate.surface = result.paths.front().Surface();
  candidate.reading = kana;
  candidate.score = (std::max)(0.1, model_best - 0.01);
  candidate.source = core::CandidateSource::SystemDictionary;
  candidate.debug_info = std::string(kUserWordPathDebug);
  candidate.rerank_signals.lattice_segment_count = result.paths.front().segments.size();
  return candidate;
}

void InferenceEngine::LogUserWordFormsLocked() const {
  if (runtime_logger_ && dictionaries_.UserWordFormsTruncated())
    runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "user_dictionary_forms",
                         {{"result", logging::RuntimeLogSafeText("truncated")}});
}

void InferenceEngine::EnableDictionaryLayer(learning::LayerId layer, bool enabled) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  dictionaries_.EnableLayer(layer, enabled);
  switch (layer) {
    case learning::LayerId::Sudachi:
      config_.dictionary.sudachi_enabled = enabled;
      break;
    case learning::LayerId::Neologd:
      config_.dictionary.neologd_enabled = enabled;
      break;
    case learning::LayerId::NamedEntity:
      config_.dictionary.named_entity_enabled = enabled;
      break;
    case learning::LayerId::TechnicalTerms:
      config_.dictionary.technical_terms_enabled = enabled;
      break;
    case learning::LayerId::User:
      config_.dictionary.user_dictionary_enabled = enabled;
      user_dictionary_enabled_ = enabled;
      break;
    case learning::LayerId::AutoWords:
      config_.dictionary.auto_words_enabled = enabled;
      break;
    case learning::LayerId::Base:
      break;
  }
}

void InferenceEngine::ApplyDictionaryConfigLocked() {
  dictionaries_.EnableLayer(learning::LayerId::Sudachi, config_.dictionary.sudachi_enabled);
  dictionaries_.EnableLayer(learning::LayerId::Neologd, config_.dictionary.neologd_enabled);
  dictionaries_.EnableLayer(learning::LayerId::NamedEntity,
                            config_.dictionary.named_entity_enabled);
  dictionaries_.EnableLayer(learning::LayerId::TechnicalTerms,
                            config_.dictionary.technical_terms_enabled);
  dictionaries_.EnableLayer(learning::LayerId::User, config_.dictionary.user_dictionary_enabled);
  dictionaries_.EnableLayer(learning::LayerId::AutoWords, config_.dictionary.auto_words_enabled);
  user_dictionary_enabled_ = config_.dictionary.user_dictionary_enabled;
}

namespace {

using SteadyClock = std::chrono::steady_clock;

double MillisecondsBetween(SteadyClock::time_point from, SteadyClock::time_point to) {
  return std::chrono::duration<double, std::milli>(to - from).count();
}

// The file lock's own timeout, as opposed to a lock that could not be made.
bool IsFileLockTimeout(const learning::FileLockFailure& failure) {
#ifdef _WIN32
  constexpr int kTimeout = ERROR_TIMEOUT;
#else
  constexpr int kTimeout = ETIMEDOUT;
#endif
  return failure.stage && std::string_view(failure.stage) == "lock-wait" &&
         failure.error.value() == kTimeout;
}

}  // namespace

// Last line of defence for the candidate window: a surface with a Private Use character is a
// broken generation (the Zenzai prompt's control markers live there), never a conversion result.
// Only those candidates go; the order and count of the rest stay as ranked.
void DropPrivateUseCandidates(std::vector<core::Candidate>& candidates) {
  candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                  [](const core::Candidate& candidate) {
                                    return ContainsPrivateUseCodepoint(candidate.surface);
                                  }),
                   candidates.end());
}

namespace {

// Whether `utf8` holds an ASCII letter (`ascii`) and/or a kana (`kana`).
struct ScriptPresence {
  bool ascii{false};
  bool kana{false};
};

ScriptPresence ScanScripts(const std::string& utf8) {
  ScriptPresence presence;
  for (size_t offset = 0; offset < utf8.size();) {
    char32_t codepoint = 0;
    if (!core::DecodeNextUtf8(utf8, offset, codepoint)) break;
    presence.ascii = presence.ascii || IsAsciiAlphaCodepoint(codepoint);
    presence.kana = presence.kana || IsKanaCodepoint(codepoint);
  }
  return presence;
}

const std::vector<std::pair<size_t, size_t>> kNoEnglishRanges;

}  // namespace

void DropMixedKanaAsciiModelCandidates(
    std::vector<core::Candidate>& candidates, const std::string& reading,
    const std::vector<std::pair<size_t, size_t>>& english_ranges) {
  // M63 section 7: the English segments are not leftover romaji.
  std::string leftover;
  std::vector<std::string> english;
  size_t cursor = 0;
  for (const auto& [begin, end] : english_ranges) {
    if (begin < cursor || end < begin || end > reading.size()) break;
    leftover.append(reading, cursor, begin - cursor);
    english.push_back(reading.substr(begin, end - begin));
    cursor = end;
  }
  leftover.append(reading, cursor, std::string::npos);
  // Only a reading that still holds raw ASCII letters (romaji the kana table could not spell)
  // makes the model blend kana and Latin letters into one surface.
  if (!ScanScripts(leftover).ascii) return;
  candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                  [&](const core::Candidate& candidate) {
                                    if (candidate.source != core::CandidateSource::Model)
                                      return false;
                                    std::string surface = candidate.surface;
                                    size_t at = 0;
                                    for (const auto& word : english) {
                                      const auto found = surface.find(word, at);
                                      if (found == std::string::npos) break;
                                      surface.erase(found, word.size());
                                      at = found;
                                    }
                                    const auto scripts = ScanScripts(surface);
                                    return scripts.ascii && scripts.kana;
                                  }),
                   candidates.end());
}

namespace {

constexpr size_t kMaxRepeatedUnit = 4;
constexpr size_t kRepeatCount = 3;

// Hiragana and katakana compare equal, full-width ASCII folds to ASCII, and ASCII letters fold to
// lower case, so a repeat in the reading matches the same repeat in the surface.
char32_t FoldForRepeatCheck(char32_t c) {
  if (c >= 0x3041 && c <= 0x3096) return c + 0x60;
  if (c >= 0xFF01 && c <= 0xFF5E) c -= 0xFEE0;
  if (c >= U'A' && c <= U'Z') return c + (U'a' - U'A');
  return c;
}

// nullopt for text that is not valid UTF-8: such a surface or reading is not judged.
std::optional<std::u32string> FoldedCodepoints(const std::string& utf8) {
  std::u32string out;
  for (size_t offset = 0; offset < utf8.size();) {
    char32_t codepoint = 0;
    if (!core::DecodeNextUtf8(utf8, offset, codepoint)) return std::nullopt;
    out.push_back(FoldForRepeatCheck(codepoint));
  }
  return out;
}

// Digits with the separators of a number or an address (`10000`, `1,000,000,000`, `192.0.0.0`).
bool IsNumberLike(const std::u32string& text) {
  bool has_digit = false;
  for (const char32_t c : text) {
    const bool digit = c >= U'0' && c <= U'9';
    has_digit = has_digit || digit;
    if (!digit && c != U',' && c != U'.' && c != U':' && c != U'-' && c != U'/') return false;
  }
  return has_digit;
}

constexpr char32_t kZeroWidthJoiner = 0x200D;
constexpr char32_t kVariationSelector16 = 0xFE0F;

// An emoji sequence joins its parts with a zero width joiner or a variation selector.
bool IsEmojiJoinSequence(const std::u32string& text) {
  return text.find(kZeroWidthJoiner) != std::u32string::npos ||
         text.find(kVariationSelector16) != std::u32string::npos;
}

// Whether `text` repeats a unit kRepeatCount times in a row where `reading` has no such run.
// A number or an emoji join sequence repeats legitimately (`10000` for いちまん), so it is not
// judged.
bool HasUnsupportedRepeat(const std::u32string& text, const std::u32string& reading) {
  for (size_t unit = 1; unit <= kMaxRepeatedUnit; ++unit) {
    const size_t run = unit * kRepeatCount;
    for (size_t i = 0; i + run <= text.size(); ++i) {
      bool repeated = true;
      for (size_t j = unit; j < run && repeated; ++j) repeated = text[i + j] == text[i + j - unit];
      if (!repeated) continue;
      const auto repeat = text.substr(i, run);
      if (!IsNumberLike(repeat) && !IsEmojiJoinSequence(repeat) &&
          reading.find(repeat) == std::u32string::npos) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

void DropRepeatedUnitModelCandidates(std::vector<core::Candidate>& candidates,
                                     const std::string& reading) {
  const auto folded_reading = FoldedCodepoints(reading);
  if (!folded_reading) return;
  candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                  [&](const core::Candidate& candidate) {
                                    if (candidate.source != core::CandidateSource::Model)
                                      return false;
                                    const auto surface = FoldedCodepoints(candidate.surface);
                                    return surface &&
                                           HasUnsupportedRepeat(*surface, *folded_reading);
                                  }),
                   candidates.end());
}

namespace {

void DropUnusableConversionCandidates(
    std::vector<core::Candidate>& candidates, const std::string& reading,
    const std::vector<std::pair<size_t, size_t>>& english_ranges) {
  DropPrivateUseCandidates(candidates);
  DropMixedKanaAsciiModelCandidates(candidates, reading, english_ranges);
  DropRepeatedUnitModelCandidates(candidates, reading);
}

}  // namespace

// Lock order for user dictionary edits: user_dict_writer_mutex_, then the
// user dictionary file lock, then state_mutex_ only to copy and to publish.
// The other takers of the file lock (forget, reset, import, SetUserDictionary)
// take learning_history_mutex_ before user_dict_writer_mutex_; nothing takes
// them the other way round. Every in-process taker of the file lock holds the
// writer mutex and keeps the file lock until it has published, so the edits
// are serialized in the order they took the file lock and none is lost.
// Waiting for another process's file lock and the disk I/O happen outside
// state_mutex_, so handshakes and queries are not held behind a dictionary
// save (DEV-1568), and outside learning_history_mutex_, so commits are not
// either (DEV-1572). The live dictionary changes only after the save succeeds.
//
// DEV-1572: the waits for the writer mutex and for the file lock share one
// budget measured from options.received. An edit that runs out of it, even
// after taking both locks, fails Busy without writing: the CLI derives its
// response wait from the same budget, and a save that starts after it could
// complete after the CLI has reported a failure.
bool InferenceEngine::EditUserDictionary(const std::function<bool(learning::UserDictionary&)>& edit,
                                         const UserDictionaryEditOptions& options) {
  UserDictionaryEditReport report;
  const auto deadline = options.received + options.wait_budget;
  const auto finish = [&](UserDictionaryEditResult result, const char* error = nullptr) {
    report.result = result;
    report.total_ms = MillisecondsBetween(options.received, SteadyClock::now());
    if (options.report) *options.report = report;
    if (error) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      RecordUserDictionaryFailureLocked(error);
    }
    return result == UserDictionaryEditResult::Ok;
  };

  auto stage_start = SteadyClock::now();
  std::unique_lock<std::timed_mutex> writer_lock(user_dict_writer_mutex_, std::defer_lock);
  const bool writer_locked = writer_lock.try_lock_until(deadline);
  report.writer_wait_ms = MillisecondsBetween(stage_start, SteadyClock::now());
  if (!writer_locked) {
    return finish(UserDictionaryEditResult::Busy, kUserDictionaryBusyError);
  }

  std::optional<learning::UserDictionary> edited;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (user_dict_) edited = *user_dict_;
  }
  if (!edited) return finish(UserDictionaryEditResult::Unavailable);
  if (before_user_dictionary_file_lock_for_tests_) before_user_dictionary_file_lock_for_tests_();

  // Disk is the cross-process source of truth for user dictionary edits.
  stage_start = SteadyClock::now();
  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - stage_start);
  learning::FileLockFailure lock_failure;
  auto file_lock = learning::AcquireExclusiveFileLockForPath(
      edited->path(), lock_failure, (std::max)(remaining, std::chrono::milliseconds::zero()));
  report.lock_wait_ms = MillisecondsBetween(stage_start, SteadyClock::now());
  if (!file_lock) {
    learning::detail::ReportPersistenceFailure(lock_failure.stage, lock_failure.error);
    return IsFileLockTimeout(lock_failure)
               ? finish(UserDictionaryEditResult::Busy, kUserDictionaryBusyError)
               : finish(UserDictionaryEditResult::LockFailed, kUserDictionaryLockError);
  }
  stage_start = SteadyClock::now();
  if (detail::UserDictionaryFileExists(*edited) && !edited->ReloadIfChanged(&report.load_skipped)) {
    report.load_ms = MillisecondsBetween(stage_start, SteadyClock::now());
    return finish(UserDictionaryEditResult::LoadFailed, kUserDictionaryLoadError);
  }
  report.load_ms = MillisecondsBetween(stage_start, SteadyClock::now());
  // user-dictionary-pos-spec section 3.2: a newer version's dictionary is not
  // changed. What was read is published, so the candidates, the list and an
  // export follow the dictionary on disk.
  if (edited->too_new()) {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      *user_dict_ = std::move(*edited);
      indexed_user_dict_ = nullptr;
    }
    return finish(UserDictionaryEditResult::DictionaryTooNew);
  }
  if (!edit(*edited)) return finish(UserDictionaryEditResult::NotFound);
  // The last point at which giving up leaves the dictionary as it was.
  if (SteadyClock::now() > deadline) {
    return finish(UserDictionaryEditResult::Busy, kUserDictionaryBusyError);
  }
  stage_start = SteadyClock::now();
  const bool saved = edited->Save();
  report.save_ms = MillisecondsBetween(stage_start, SteadyClock::now());
  if (!saved) return finish(UserDictionaryEditResult::SaveFailed, kUserDictionarySaveError);

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    *user_dict_ = std::move(*edited);
    indexed_user_dict_ = nullptr;
  }
  return finish(UserDictionaryEditResult::Ok);
}

void InferenceEngine::SetBeforeUserDictionaryFileLockForTests(std::function<void()> hook) {
  before_user_dictionary_file_lock_for_tests_ = std::move(hook);
}

void InferenceEngine::SetBeforeLearningSaveForTests(
    std::function<void(std::chrono::milliseconds)> hook) {
  before_learning_save_for_tests_ = std::move(hook);
}

void InferenceEngine::SetLatticeFallbackBudgetForTests(std::chrono::nanoseconds budget) {
  lattice_fallback_budget_ns_.store(budget.count(), std::memory_order_relaxed);
}

void InferenceEngine::SetBenchInstructionProfile(std::string profile) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  bench_instruction_profile_ = std::move(profile);
}

void InferenceEngine::ResetNllBreakerForBench() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  ++nll_config_revision_;
}

void InferenceEngine::SetNllContextObserverForTests(
    std::function<void(const core::ConversionContext&)> hook) {
  nll_context_observer_for_tests_ = std::move(hook);
}

void InferenceEngine::SetNllRerankForTests(NllRerankForTests hook) {
  nll_rerank_for_tests_ = std::move(hook);
}

void InferenceEngine::SetTypoHypothesisNllObserverForBench(
    std::function<void(const TypoHypothesisNllObservation&)> observer) {
  typo_hypothesis_nll_observer_ = std::move(observer);
}

void InferenceEngine::SetTypoHypothesisNllForTests(TypoHypothesisNllForTests hook) {
  typo_hypothesis_nll_for_tests_ = std::move(hook);
}

void InferenceEngine::SetTinyRerankerFeatureObserverForTests(
    TinyRerankerFeatureObserverForTests hook) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  tiny_reranker_feature_observer_for_tests_ = std::move(hook);
}

bool InferenceEngine::AddUserWord(const learning::UserWord& word,
                                  const UserDictionaryEditOptions& options) {
  return EditUserDictionary(
      [&word](learning::UserDictionary& dict) {
        dict.Add(word);
        return true;
      },
      options);
}

bool InferenceEngine::RemoveUserWord(const std::string& word, const std::string& ruby,
                                     const UserDictionaryEditOptions& options) {
  return EditUserDictionary([&](learning::UserDictionary& dict) { return dict.Remove(word, ruby); },
                            options);
}

void InferenceEngine::SetTinyRerankerRuntimeFactoryForTests(
    reranker::TinyRerankerRuntime::Factory factory,
    std::optional<std::chrono::milliseconds> watchdog_timeout) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  tiny_reranker_.SetFactoryForTests(std::move(factory), watchdog_timeout);
}

bool InferenceEngine::WaitForTinyRerankerLoad(std::chrono::milliseconds timeout) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return !tiny_reranker_privacy_secure_ && tiny_reranker_.WaitForLoad(timeout);
}

void InferenceEngine::SetTinyRerankerPrivacyMode(bool secure) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  tiny_reranker_privacy_secure_ = secure;
}

void InferenceEngine::SetTinyRerankerModelDirectories(std::filesystem::path user_models,
                                                      std::filesystem::path bundled_models) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  tiny_reranker_.SetModelDirectories(std::move(user_models), std::move(bundled_models));
}

void InferenceEngine::ApplyTinyRerankerLocked(std::vector<core::Candidate>& candidates, bool secure,
                                              const std::atomic<bool>* cancel,
                                              reranker::TinyRerankerRuntime::Deadline deadline,
                                              const reranker::TinyRerankerBatch& batch) {
  LogTinyRerankOutcome(tiny_reranker_.Apply(candidates, secure || tiny_reranker_privacy_secure_,
                                            cancel, deadline, &batch));
}

void InferenceEngine::LogTinyRerankOutcome(reranker::TinyRerankOutcome outcome) const {
  if (!runtime_logger_ || !runtime_logger_->enabled()) return;
  if (const char* reason = reranker::TinyRerankReason(outcome)) {
    const char* load_error = tiny_reranker_.load_error();
    if (outcome == reranker::TinyRerankOutcome::LoadFailed && load_error) {
      runtime_logger_->Log(logging::RuntimeLogLevel::Info, "tiny_rerank",
                           {{"tiny_used", false},
                            {"reason", logging::RuntimeLogSafeText(reason)},
                            {"load_error", logging::RuntimeLogSafeText(load_error)}});
      return;
    }
    runtime_logger_->Log(logging::RuntimeLogLevel::Info, "tiny_rerank",
                         {{"tiny_used", false}, {"reason", logging::RuntimeLogSafeText(reason)}});
  } else if (outcome == reranker::TinyRerankOutcome::Applied) {
    runtime_logger_->Log(logging::RuntimeLogLevel::Info, "tiny_rerank", {{"tiny_used", true}});
  }
}

void InferenceEngine::ObserveTinyRerankerFeaturesLocked(
    std::vector<core::Candidate>& candidates, const std::atomic<bool>* cancel,
    std::span<const reranker::UserSignals> user) const {
  if (!tiny_reranker_feature_observer_for_tests_ ||
      (cancel && cancel->load(std::memory_order_relaxed))) {
    return;
  }
  std::vector<std::array<float, 12>> features;
  features.reserve(candidates.size());
  for (auto& candidate : candidates) {
    auto& signals = candidate.rerank_signals;
    if (signals.candidate_length == 0) {
      signals.candidate_length = core::ComputeCandidateLength(candidate.surface);
    }
    features.push_back(reranker::ExtractFeaturesV1(
        signals, user.empty() ? reranker::UserSignals{} : user[features.size()]));
  }
  tiny_reranker_feature_observer_for_tests_(candidates, features);
}

std::vector<core::Candidate> InferenceEngine::ApplyRerankerOrRaw(
    const std::string& kana, std::vector<core::Candidate> candidates, uint64_t now_epoch_sec,
    const std::atomic<bool>* cancel) {
  const auto canceled = [cancel] { return cancel && cancel->load(std::memory_order_relaxed); };
  if (canceled()) return {};
  try {
    // Without a store the M7 path below returns the raw order unchanged.
    if (config_.user_learning_scorer_enabled && store_) {
      // M54 section 7 scoring; off by default so the ranking and the
      // benchmark baseline stay on the M7 reranker until M52 calibrates it.
      auto ranked = candidates;
      UserLearningScorer(store_, nullptr, {}).Score({kana, {}, now_epoch_sec}, ranked);
      return canceled() ? std::vector<core::Candidate>{} : std::move(ranked);
    }
    // Do not move candidates into Apply: fallback needs the raw order/scores.
    auto ranked = reranker_.Apply(kana, candidates, now_epoch_sec, cancel);
    return canceled() ? std::vector<core::Candidate>{} : std::move(ranked);
  } catch (const std::exception&) {
    last_error_ = "reranker failed";
    return canceled() ? std::vector<core::Candidate>{} : std::move(candidates);
  } catch (...) {
    last_error_ = "reranker failed: unknown exception";
    return canceled() ? std::vector<core::Candidate>{} : std::move(candidates);
  }
}

bool InferenceEngine::LoadModel() { return LoadModelWithResult().ok; }

bool InferenceEngine::LoadModel(const ModelLoadOptions& options) {
  return LoadModelWithResult(options).ok;
}

bool InferenceEngine::StartModelPreload(ModelLoadOptions options) {
  if (options.path.empty()) {
    return false;
  }
  std::lock_guard<std::mutex> thread_lock(model_preload_thread_mutex_);
  if (model_preload_thread_.joinable()) {
    model_preload_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    model_preload_in_progress_ = true;
  }
  try {
    model_preload_thread_ = std::thread([this, options = std::move(options)]() mutable {
      core::ReserveCurrentThreadStack();
      (void)LoadModelWithResult(options);
      std::lock_guard<std::mutex> lock(state_mutex_);
      model_preload_in_progress_ = false;
    });
  } catch (...) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    model_preload_in_progress_ = false;
    throw;
  }
  return true;
}

void InferenceEngine::WaitForModelPreload() {
  std::lock_guard<std::mutex> lock(model_preload_thread_mutex_);
  if (model_preload_thread_.joinable()) {
    model_preload_thread_.join();
  }
}

ModelLoadResult InferenceEngine::LoadModelWithResult() {
  const auto current = config();
  return LoadModelWithResult(ModelLoadOptions{current.model_path, current.backend,
                                              current.n_gpu_layers, current.inference_threads});
}

ModelLoadResult InferenceEngine::LoadModelWithResult(const ModelLoadOptions& options) {
  std::lock_guard<std::mutex> load_lock(model_load_mutex_);
  ModelLoadResult result;
  EngineConfig next_config;
  // The load runs without state_mutex_, and ApplyConfig may change the thread count meanwhile
  // (DEV-1684). Every write-back below keeps such a count instead of the one this load began with.
  // ApplyConfig is the only other writer of a model field, so the other fields need no check.
  std::optional<int32_t> threads_at_start;
  const auto adopt_applied_threads = [&] {
    if (config_.inference_threads != threads_at_start) {
      next_config.inference_threads = config_.inference_threads;
    }
  };
  // The model load boundary saves the learning stores (learning-data-management-
  // spec section 11), before state_mutex_.
  (void)FlushTypoStore();
  (void)SaveLearningStore(std::chrono::milliseconds::zero());
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    // Section 8.5.3: checked again under the load lock, so a SafeMode entered
    // after the Dispatcher's own check still stops the load.
    if (!options.path.empty() && health_.state() == HealthState::SafeMode) {
      result.error = "safe_mode";
      return result;
    }
    next_config = config_;
    threads_at_start = config_.inference_threads;
    next_config.model_path = options.path;
    // Section 8.5.1: a reload is accepted once it starts, and only a model the
    // engine can actually load again takes it out of DegradedModel.
    if (!options.path.empty() && health_.state() == HealthState::DegradedModel) {
      (void)ApplyHealthEventLocked(HealthEvent::ModelReloadAccepted);
    }
    next_config.backend = options.backend;
    next_config.n_gpu_layers = options.n_gpu_layers;
    if (options.n_threads) {
      next_config.inference_threads = options.n_threads;
    }
  }

  if (next_config.model_path.empty()) {
    // No model path means the MVP converter remains active as the fallback.
    std::lock_guard<std::mutex> lock(state_mutex_);
    adopt_applied_threads();
    ApplyModelConfigFields(config_, next_config);
    model_loaded_ = false;
    model_converter_.reset();
    active_converter_ = fallback_converter_;
    last_error_.reset();
    model_runtime_error_.reset();
    result.ok = true;
    return result;
  }

  if (options.before_probe_for_tests) {
    options.before_probe_for_tests();
  }

  auto probe = ProbeZenzaiGgufModel(next_config.model_path);
  if (!probe.ok) {
    result.error = "model file probe failed";
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!model_loaded_) {
      adopt_applied_threads();
      ApplyModelConfigFields(config_, next_config);
      model_converter_.reset();
      active_converter_ = fallback_converter_;
      last_error_ = result.error;
      model_runtime_error_.reset();
      NoteModelLoadFailedLocked();
    }
    return result;
  }

  // A backend this build cannot attempt is detected here rather than tried.
  // Spec 4.4 keeps this CUDA fallback a successful load that only warns.
  if (next_config.backend == BackendKind::Cuda && !CompiledBackendsForThisBuild().cuda) {
    next_config.backend = BackendKind::Cpu;
    result.error = "CUDA backend is not linked yet; loaded GGUF with CPU fallback";
  }
  ZenzaiRuntimeOptions runtime_options;
  runtime_options.use_vulkan = next_config.backend == BackendKind::Vulkan;
  runtime_options.n_gpu_layers = runtime_options.use_vulkan ? options.n_gpu_layers.value_or(-1) : 0;
  runtime_options.n_threads = next_config.inference_threads;
  runtime_options.mock_candidates_for_tests = options.mock_zenzai_candidates_for_tests;
  runtime_options.prompt_format = options.prompt_format;
  if (!runtime_options.prompt_format && options.resolve_prompt_format) {
    runtime_options.prompt_format = options.resolve_prompt_format();
  }
  const auto load = [&]() {
    try {
      if (options.before_load_for_tests) {
        options.before_load_for_tests(next_config.backend);
      }
      auto loaded = LoadZenzaiGgufModel(next_config.model_path, runtime_options);
      // Spec 5: a read load after a failed mapping still serves; only the log says so.
      if (loaded.mmap.fallback && runtime_logger_) {
        runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "model_mmap_fallback",
                             {{"reason", logging::RuntimeLogSafeText(std::string(
                                             MmapFallbackReasonName(*loaded.mmap.fallback)))},
                              {"result", logging::RuntimeLogSafeText(loaded.ok ? "ok" : "error")}});
      }
      return loaded;
    } catch (const std::exception&) {
      ZenzaiLoadResult failed;
      failed.error = "model initialization failed";
      failed.failure = ZenzaiLoadFailure::Exception;
      return failed;
    } catch (...) {
      ZenzaiLoadResult failed;
      failed.error = "model initialization failed: unknown exception";
      failed.failure = ZenzaiLoadFailure::Exception;
      return failed;
    }
  };
  auto loaded = load();
  std::optional<std::string> backend_error;
  std::string vulkan_failure;
  if (!loaded.ok && runtime_options.use_vulkan) {
    vulkan_failure = ZenzaiLoadFailureName(loaded.failure);
    backend_error = "Vulkan initialization failed; using CPU fallback";
    next_config.backend = BackendKind::Cpu;
    runtime_options.use_vulkan = false;
    runtime_options.n_gpu_layers = 0;
    loaded = load();
    result.error = backend_error;
  }
  if (!loaded.ok) {
    // Each backend's reason is a fixed word (docs/zenzai-inference-spec.md section 7.4); the
    // loader's error text can carry the model path or llama.cpp output, so it is never kept.
    const std::string cpu_failure = ZenzaiLoadFailureName(loaded.failure);
    result.error = backend_error ? "Vulkan: " + vulkan_failure + "; CPU: " + cpu_failure
                                 : "CPU: " + cpu_failure;
    // docs/model-management-spec.md section 5.3 (fixed words only, dev-infrastructure-spec 7.6).
    if (runtime_logger_) {
      runtime_logger_->Log(
          logging::RuntimeLogLevel::Error, "model_load",
          {{"result", logging::RuntimeLogSafeText("error")},
           {"error_code", logging::RuntimeLogSafeText("business")},
           {"reason", logging::RuntimeLogSafeText("backend_load_failed")},
           {"backend", logging::RuntimeLogSafeText(std::string(BackendName(next_config.backend)))},
           {"fallback", logging::RuntimeLogSafeText(backend_error ? "vulkan_then_cpu" : "none")}});
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!model_loaded_) {
      adopt_applied_threads();
      ApplyModelConfigFields(config_, next_config);
      model_converter_.reset();
      active_converter_ = fallback_converter_;
      last_error_ = result.error;
      model_runtime_error_.reset();
      NoteModelLoadFailedLocked();
    }
    return result;
  }
  auto next_converter =
      std::make_shared<ZenzaiModelConverter>(std::move(loaded), fallback_converter_.get());
  std::lock_guard<std::mutex> lock(state_mutex_);
  // The probe and load ran without state_mutex_, so SafeMode may have begun
  // since the check at the top; a model loaded across that must not go live.
  if (health_.state() == HealthState::SafeMode) {
    result.error = "safe_mode";
    return result;
  }
  adopt_applied_threads();
  // The new converter is not published yet, so nothing else can be decoding on it and setting
  // its count needs no converter_call_mutex_. An ApplyConfig after the publish below sees this
  // converter and sets its own count on it, as for any loaded model.
  if (next_config.inference_threads && next_config.inference_threads != runtime_options.n_threads) {
    next_converter->SetThreadCount(*next_config.inference_threads);
  }
  ApplyModelConfigFields(config_, next_config);
  model_converter_ = std::move(next_converter);
  active_converter_ = model_converter_;
  model_loaded_ = true;
  last_error_ = backend_error;
  model_runtime_error_.reset();
  // model_loaded_ is what Health reports, so this is the model_loaded == true
  // that the RecoveringModel exit waits for.
  if (health_.state() == HealthState::RecoveringModel) {
    (void)ApplyHealthEventLocked(HealthEvent::ModelLoadConfirmed);
  }
  result.ok = true;
  return result;
}

void InferenceEngine::NoteModelLoadFailedLocked() {
  // A failed load that leaves an earlier model serving is not a degradation;
  // callers only get here once the engine has fallen back.
  if (health_.state() == HealthState::RecoveringModel) {
    (void)ApplyHealthEventLocked(HealthEvent::ModelRecoveryFailed);
  } else if (health_.state() == HealthState::Healthy) {
    (void)ApplyHealthEventLocked(HealthEvent::ModelFailed);
  }
}

std::optional<HealthTransition> InferenceEngine::ApplyHealthEvent(HealthEvent event) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return ApplyHealthEventLocked(event);
}

std::optional<HealthTransition> InferenceEngine::ApplyHealthEventLocked(HealthEvent event) {
  const auto from = health_.state();
  const auto transition = health_.Apply(event);
  if (transition && transition->to == HealthState::SafeMode) ClearTypoLearningLocked();
  if (transition && (from == HealthState::SafeMode || transition->to == HealthState::SafeMode))
    SyncExposurePolicyLocked();
  if (runtime_logger_) {
    if (transition) {
      runtime_logger_->Log(
          logging::RuntimeLogLevel::Info, "health_state_transition",
          {{"from", logging::RuntimeLogSafeText(std::string(HealthStateName(transition->from)))},
           {"to", logging::RuntimeLogSafeText(std::string(HealthStateName(transition->to)))},
           {"event", logging::RuntimeLogSafeText(std::string(HealthEventName(event)))}});
    } else {
      runtime_logger_->Log(
          logging::RuntimeLogLevel::Warn, "health_state_rejected",
          {{"from", logging::RuntimeLogSafeText(std::string(HealthStateName(from)))},
           {"event", logging::RuntimeLogSafeText(std::string(HealthEventName(event)))}});
    }
  }
  return transition;
}

void InferenceEngine::RestoreHealthState(HealthState state) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  health_ = HealthStateMachine(state);
  if (state == HealthState::SafeMode) ClearTypoLearningLocked();
  SyncExposurePolicyLocked();
  if (runtime_logger_) {
    runtime_logger_->Log(
        logging::RuntimeLogLevel::Info, "health_state_restored",
        {{"to", logging::RuntimeLogSafeText(std::string(HealthStateName(state)))}});
  }
}

HealthState InferenceEngine::health_state() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return health_.state();
}

void InferenceEngine::ApplyConfig(const EngineConfig& config) {
  std::shared_ptr<core::IConverter> model_converter;
  bool threads_changed = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    threads_changed = config.inference_threads != config_.inference_threads;
    ApplyConfigLocked(config);
    model_converter = model_converter_;
  }
  // Spec 6.2: a new thread count reaches the loaded model at once, not at its next load. The
  // context is the one Convert decodes on, so the change waits for an in-flight conversion;
  // an unchanged count does not wait.
  if (!threads_changed || !config.inference_threads || !model_converter) return;
  std::lock_guard<std::mutex> converter_lock(converter_call_mutex_);
  if (auto* zenzai = dynamic_cast<ZenzaiModelConverter*>(model_converter.get())) {
    zenzai->SetThreadCount(*config.inference_threads);
  }
}

void InferenceEngine::ApplyConfigLocked(const EngineConfig& config) {
  config_.dictionary = config.dictionary;
  ApplyDictionaryConfigLocked();
  config_.rewriters = config.rewriters;
  config_.app_profiles = config.app_profiles;
  config_.english = config.english;
  config_.nll = ClampNllConfig(config.nll);
  config_.tiny_reranker = reranker::ClampTinyRerankerConfig(config.tiny_reranker);
  tiny_reranker_.SetConfig(config_.tiny_reranker);
  config_.exposure_trace_enabled = config.exposure_trace_enabled;
  SyncExposurePolicyLocked();
  ++nll_config_revision_;
  config_.lattice = config.lattice;
  config_.enable_live_conversion = config.enable_live_conversion;
  config_.dynamic_punctuation = config.dynamic_punctuation;
  config_.segment_boundary_confidence = config.segment_boundary_confidence;
  config_.punctuation_rules_path = config.punctuation_rules_path;
  config_.inference_threads = config.inference_threads;
  config_.inference_lane = config.inference_lane;
  config_.max_candidates = config.max_candidates;
  config_.max_context_length = config.max_context_length;
  config_.learning_alpha = config.learning_alpha;
  config_.user_learning_scorer_enabled = config.user_learning_scorer_enabled;
  config_.learning_flush_every_n = config.learning_flush_every_n;
  config_.learning_flush_interval_sec = config.learning_flush_interval_sec;
  config_.learning_max_records = config.learning_max_records;
  config_.learning_min_weight = config.learning_min_weight;
  config_.prediction_learning_max_entries = config.prediction_learning_max_entries;
  config_.prediction_learning_min_score = config.prediction_learning_min_score;
  config_.user_word_default_score = config.user_word_default_score;
  config_.typo_correction_mode = config.typo_correction_mode;
  config_.typo_min_count = config.typo_min_count;
  config_.typo_max_reading_hypotheses = config.typo_max_reading_hypotheses;
  config_.typo_min_confidence_for_ranking = config.typo_min_confidence_for_ranking;
  config_.typo_min_confidence_for_top_candidate = config.typo_min_confidence_for_top_candidate;
  config_.typo_record_app_name = config.typo_record_app_name;
  config_.typo_hypothesis_max_reading = config.typo_hypothesis_max_reading;
  config_.typo_hypothesis_max_keys = config.typo_hypothesis_max_keys;
  config_.auto_word_mining_enabled = config.auto_word_mining_enabled;
  config_.auto_word_trending_enabled = config.auto_word_trending_enabled;
  config_.auto_word_trending_interval_hours = config.auto_word_trending_interval_hours;
  config_.auto_word_auto_register = config.auto_word_auto_register;
  config_.auto_word_min_count = config.auto_word_min_count;
  config_.auto_word_default_score = config.auto_word_default_score;
}

BackendKind InferenceEngine::backend() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return config_.backend;
}

EngineConfig InferenceEngine::config() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return config_;
}

std::vector<core::Candidate> InferenceEngine::QueryRewriters(const RewriterConfig& config,
                                                             const std::string& reading,
                                                             const std::string& trigger,
                                                             std::vector<core::Candidate> ordinary,
                                                             size_t max_candidates) {
  if (!trigger.empty()) {
    if (!reading.empty() || !config.emoji_enabled || !config.trigger_enabled) return {};
    const auto index = rewriter_data_.Get(true, config, runtime_logger_);
    return index ? index->SearchTrigger(trigger, max_candidates) : std::vector<core::Candidate>{};
  }
  std::vector<core::Candidate> symbols, emoji;
  if (const auto index = rewriter_data_.Get(false, config, runtime_logger_))
    symbols = index->LookupReading(reading);
  if (const auto index = rewriter_data_.Get(true, config, runtime_logger_))
    emoji = index->LookupReading(reading);
  return core::MergeRewriterCandidates(std::move(ordinary), std::move(symbols), std::move(emoji),
                                       max_candidates);
}

EngineHealthSnapshot InferenceEngine::health_snapshot() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  EngineHealthSnapshot snapshot;
  snapshot.backend = config_.backend;
  snapshot.model_loaded = model_loaded_;
  snapshot.model_preload_in_progress = model_preload_in_progress_;
  snapshot.model_path = config_.model_path;
  snapshot.last_error = last_error_ ? last_error_ : model_runtime_error_;
  snapshot.learning_entries = store_ ? store_->size() : 0;
  snapshot.user_dict_entries = user_dict_ ? user_dict_->Size() : 0;
  snapshot.health_state = health_.state();
  if (model_loaded_) {
    if (const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(model_converter_.get())) {
      snapshot.prompt_format = zenzai->info().prompt_format;
    }
  }
  return snapshot;
}

bool InferenceEngine::model_loaded() const { return model_loaded_.load(); }

bool InferenceEngine::model_preload_in_progress() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return model_preload_in_progress_;
}

std::optional<std::string> InferenceEngine::last_error() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return last_error_;
}

std::optional<std::string> InferenceEngine::effective_last_error() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (last_error_) {
    return last_error_;
  }
  return model_runtime_error_;
}

std::optional<ZenzaiDecodeStats> InferenceEngine::last_zenzai_decode_stats() const {
  std::shared_ptr<core::IConverter> converter;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!model_converter_ || active_converter_ != model_converter_) return std::nullopt;
    converter = model_converter_;
  }
  std::lock_guard<std::mutex> converter_lock(converter_call_mutex_);
  const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(converter.get());
  if (!zenzai) return std::nullopt;
  return zenzai->last_decode_stats();
}

std::optional<int32_t> InferenceEngine::model_thread_count() const {
  std::shared_ptr<core::IConverter> converter;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!model_converter_) return std::nullopt;
    converter = model_converter_;
  }
  std::lock_guard<std::mutex> converter_lock(converter_call_mutex_);
  const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(converter.get());
  return zenzai ? zenzai->thread_count() : std::nullopt;
}

void InferenceEngine::MirrorModelRuntimeErrorLocked(
    const std::shared_ptr<core::IConverter>& converter) {
  auto* zenzai = dynamic_cast<ZenzaiModelConverter*>(converter.get());
  if (zenzai && active_converter_ == converter) {
    model_runtime_error_ = SafeModelRuntimeError(zenzai->last_error());
  }
}

std::vector<core::Candidate> InferenceEngine::QueryCandidates(const std::string& kana,
                                                              const std::string& context,
                                                              uint64_t now_epoch_sec) {
  return QueryCandidates(kana, context, now_epoch_sec, nullptr);
}

std::vector<core::Candidate> InferenceEngine::QueryCandidates(const std::string& kana,
                                                              const std::string& context,
                                                              uint64_t now_epoch_sec,
                                                              const std::atomic<bool>* cancel,
                                                              uint32_t max_candidates, bool live,
                                                              const InferenceTelemetry* telemetry) {
  return QueryCandidatesEx(kana, context, now_epoch_sec, cancel, max_candidates, live, telemetry)
      .candidates;
}

InferenceEngine::CandidatesResult InferenceEngine::QueryCandidatesEx(
    const std::string& requested_kana, const std::string& context, uint64_t now_epoch_sec,
    const std::atomic<bool>* cancel, uint32_t max_candidates, bool live,
    const InferenceTelemetry* telemetry, const TagBoosts* tag_boosts,
    const MixedConversionOptions* mixed) {
  return QueryFilteredCandidates(requested_kana, context, now_epoch_sec, cancel, max_candidates,
                                 live, telemetry, tag_boosts, mixed, LatticeUse::All);
}

InferenceEngine::CandidatesResult InferenceEngine::QueryFilteredCandidates(
    const std::string& requested_kana, const std::string& context, uint64_t now_epoch_sec,
    const std::atomic<bool>* cancel, uint32_t max_candidates, bool live,
    const InferenceTelemetry* telemetry, const TagBoosts* tag_boosts,
    const MixedConversionOptions* mixed, LatticeUse lattice_use) {
  auto result =
      QueryCandidatesExImpl(requested_kana, context, now_epoch_sec, cancel, max_candidates, live,
                            telemetry, tag_boosts, mixed, lattice_use);
  DropUnusableConversionCandidates(result.candidates, requested_kana,
                                   mixed ? mixed->english_ranges : kNoEnglishRanges);
  return result;
}

std::optional<core::Candidate> InferenceEngine::QueryLiveConversion(
    const std::string& kana, const std::string& context, uint64_t now_epoch_sec,
    const std::atomic<bool>* cancel, const InferenceTelemetry* telemetry,
    const MixedConversionOptions* mixed) {
  if (kana.empty()) return std::nullopt;
  // The active converter, as the per-key live query uses: a loaded model gives
  // its single live beam, without the model it is the fallback converter. The
  // list is not cut to one before the same final filters as the candidate
  // window, so a dropped broken generation leaves the next candidate.
  auto result = QueryCandidatesExImpl(kana, context, now_epoch_sec, cancel, 0, true, telemetry,
                                      nullptr, mixed);
  DropUnusableConversionCandidates(result.candidates, kana,
                                   mixed ? mixed->english_ranges : kNoEnglishRanges);
  if (result.candidates.empty()) return std::nullopt;
  return std::move(result.candidates.front());
}

bool InferenceEngine::ReadingIsAWord(const std::string& kana, uint64_t now_epoch_sec) {
  learning::AutoWordStore* auto_words = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!DictionaryCandidates(dictionaries_, kana, learning::LookupMode::Exact, now_epoch_sec, 1,
                              false, config_.user_word_default_score, nullptr)
             .empty())
      return true;
    if (user_dict_ && user_dictionary_enabled_ && !user_dict_->Lookup(kana).empty()) return true;
    if (config_.dictionary.auto_words_enabled) auto_words = auto_word_store_;
  }
  // As in QueryCandidatesExImpl, the auto-word store is read outside the engine state lock.
  return auto_words && !auto_words->LookupConfirmed(kana).empty();
}

InferenceEngine::CandidatesResult InferenceEngine::QueryAmbiguousCandidatesEx(
    const std::string& kana, const std::vector<std::string>& alternatives,
    const std::string& context, uint64_t now_epoch_sec, const std::atomic<bool>* cancel,
    uint32_t max_candidates, const InferenceTelemetry* telemetry, const TagBoosts* tag_boosts,
    const MixedConversionOptions* mixed) {
  const auto alternative =
      std::find_if(alternatives.begin(), alternatives.end(), [&](const std::string& reading) {
        return !reading.empty() && reading.size() <= kana.size() && reading != kana;
      });
  // typo-correction-learning-spec section 12.7: a typed reading compared with another one gets no
  // reading hypothesis, so what a switch keeps of it (DEV-1734) and the learning weighed for it
  // (DEV-1773) are its own words.
  MixedConversionOptions compared = mixed ? *mixed : MixedConversionOptions{};
  compared.typo_hypotheses = false;
  auto typed =
      QueryCandidatesEx(kana, context, now_epoch_sec, cancel, max_candidates, false, telemetry,
                        tag_boosts, alternative == alternatives.end() ? mixed : &compared);
  // An M35 correction replaced the reading the alternatives were made from, and
  // a conversion that already ran out of time leaves none for a second one.
  if (alternative == alternatives.end() || !typed.corrected_reading.empty() ||
      typed.model_deadline_exceeded || (cancel && cancel->load(std::memory_order_relaxed)))
    return typed;
  // DEV-2101: without the lattice, so the other reading's dictionary candidates appended below
  // are its words, not the lattice's paths of it (the DEV-1773 behavior). DEV-2366: when neither
  // reading is a word as a whole (naibugenninn), its first stage 1 paths (内部原因) come too; a
  // word on either side (konnichiha, genninn) keeps it to the words.
  const auto other_lattice =
      !ReadingIsAWord(kana, now_epoch_sec) && !ReadingIsAWord(*alternative, now_epoch_sec)
          ? LatticeUse::OtherReadingPaths
          : LatticeUse::None;
  MixedConversionOptions other_options;
  // The other reading is a second interpretation of the same keystrokes.
  other_options.typo_correction = false;
  other_options.capture_exposure_features = compared.capture_exposure_features;
  other_options.nll_privacy_secure = compared.nll_privacy_secure || compared.secure;
  // The request's own deadline bounds the alternative's conversion too, its lattice included
  // (lattice-conversion-spec section 3.2).
  other_options.deadline = compared.deadline;
  auto other = QueryFilteredCandidates(*alternative, context, now_epoch_sec, cancel, max_candidates,
                                       false, telemetry, tag_boosts, &other_options, other_lattice);
  const auto best_model_score = [](const CandidatesResult& result) -> std::optional<double> {
    std::optional<double> best;
    for (const auto& candidate : result.candidates)
      if (candidate.source == core::CandidateSource::Model && std::isfinite(candidate.score))
        best = best ? (std::max)(*best, candidate.score) : candidate.score;
    return best;
  };
  // Appends `from`'s candidates whose surfaces `into` lacks, keeping their own
  // reading, so the reading not chosen stays in the window: its first `limit`
  // ones when `dictionary_only` is false, its dictionary words otherwise.
  const auto transfer_exposure = [](CandidatesResult& into, const CandidatesResult& from,
                                    const core::Candidate& candidate) {
    std::erase_if(into.exposure_features,
                  [&](const auto& row) { return row.surface == candidate.surface; });
    if (auto it = std::find_if(from.exposure_features.begin(), from.exposure_features.end(),
                               [&](const auto& row) { return row.Matches(candidate); });
        it != from.exposure_features.end())
      into.exposure_features.push_back(*it);
  };
  const auto append_other = [&](CandidatesResult& into, CandidatesResult& from,
                                bool dictionary_only, size_t limit) {
    size_t appended = 0;
    for (auto& candidate : from.candidates) {
      if (appended == limit) break;
      if (dictionary_only && candidate.source != core::CandidateSource::SystemDictionary &&
          candidate.source != core::CandidateSource::UserDictionary)
        continue;
      const bool shown =
          std::any_of(into.candidates.begin(), into.candidates.end(),
                      [&](const core::Candidate& c) { return c.surface == candidate.surface; });
      if (shown) continue;
      transfer_exposure(into, from, candidate);
      into.candidates.push_back(std::move(candidate));
      ++appended;
    }
  };
  const auto typed_score = best_model_score(typed);
  const auto other_score = best_model_score(other);
  // Returns the other reading's whole result; only with model scores for both
  // readings, neither cut short by its deadline (a partial generation).
  const auto model_switch = [&]() {
    if (other.corrected_reading.empty()) other.corrected_reading = *alternative;
    // A wrong switch (sennenn to 遷延 over 千年) keeps the typed reading's best
    // words reachable; with a model they are mostly model candidates.
    append_other(other, typed, false, kAmbiguousReadingTypedKept);
    return std::move(other);
  };
  const bool models_comparable = typed_score && other_score && !other.model_deadline_exceeded &&
                                 !typed.model_deadline_exceeded;
  // DEV-1773: what the user committed decides first. Each reading's evidence is
  // the best decayed learning weight among its shown candidates, under that
  // reading, as the reranker reads the store. A secure request never gets here
  // (the Dispatcher converts it as typed); learning_allowed only gates writes
  // (privacy-and-secure-input-spec section 5.1.1), as for the reranker.
  double typed_learned = 0.0;
  double other_learned = 0.0;
  std::vector<bool> other_is_learned(other.candidates.size(), false);
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (store_) {
      for (const auto& candidate : typed.candidates)
        typed_learned =
            (std::max)(typed_learned, store_->Score(kana, candidate.surface, now_epoch_sec));
      for (size_t i = 0; i < other.candidates.size(); ++i) {
        const double weight =
            store_->Score(*alternative, other.candidates[i].surface, now_epoch_sec);
        other_is_learned[i] = weight > 0.0;
        other_learned = (std::max)(other_learned, weight);
      }
    }
  }
  if (typed_learned > 0.0 || other_learned > 0.0) {
    // A tie keeps the typed reading (sannin stays 三人).
    if (other_learned > typed_learned) {
      if (models_comparable) return model_switch();
      // Without a usable model the typed reading's words all stay: only the
      // other reading's learned words move to the front, with their own reading.
      std::vector<core::Candidate> learned_front;
      for (size_t i = 0; i < other.candidates.size(); ++i) {
        if (!other_is_learned[i]) continue;
        transfer_exposure(typed, other, other.candidates[i]);
        learned_front.push_back(other.candidates[i]);
      }
      const auto is_learned_surface = [&](const core::Candidate& c) {
        return std::any_of(learned_front.begin(), learned_front.end(),
                           [&](const core::Candidate& l) { return l.surface == c.surface; });
      };
      for (auto* list : {&typed.candidates, &other.candidates})
        list->erase(std::remove_if(list->begin(), list->end(), is_learned_surface), list->end());
      typed.candidates.insert(typed.candidates.begin(),
                              std::make_move_iterator(learned_front.begin()),
                              std::make_move_iterator(learned_front.end()));
    }
    if (!typed_score || !other_score)
      append_other(typed, other, true, (std::numeric_limits<size_t>::max)());
    return typed;
  }
  if (models_comparable && *other_score > *typed_score + kAmbiguousReadingModelMargin)
    return model_switch();
  // Without a model the other reading's candidates past its dictionary words are
  // the fallback's identity and long-vowel guesses.
  if (!typed_score || !other_score)
    append_other(typed, other, true, (std::numeric_limits<size_t>::max)());
  return typed;
}

InferenceEngine::CandidatesResult InferenceEngine::QueryCandidatesExImpl(
    const std::string& requested_kana, const std::string& context, uint64_t now_epoch_sec,
    const std::atomic<bool>* cancel, uint32_t max_candidates, bool live,
    const InferenceTelemetry* telemetry, const TagBoosts* tag_boosts,
    const MixedConversionOptions* mixed, LatticeUse lattice_use) {
  auto canceled = [cancel]() { return cancel && cancel->load(std::memory_order_relaxed); };
  const bool lattice_allowed = lattice_use == LatticeUse::All;
  // Stage 1 (lattice-conversion-spec section 3.2), for another reading too under DEV-2366.
  const bool stage1_allowed = lattice_use != LatticeUse::None;
  const auto stage1_paths = [&](uint32_t effective_max_candidates) {
    const auto paths = LatticePathCount(effective_max_candidates, live);
    return lattice_use == LatticeUse::OtherReadingPaths
               ? (std::min)(paths, kAmbiguousReadingLatticePaths)
               : paths;
  };
  // Section 3.5 (DEV-2365): only the whole typed reading's search with N = 8 takes alternative
  // paths; not live conversion, another reading or a first segment.
  const auto stage1_alternatives = [&](size_t paths, const std::string& remaining) {
    return lattice_use == LatticeUse::All && paths == kLatticeMaxPaths && remaining.empty()
               ? kLatticeAlternativePaths
               : size_t{0};
  };

  if (canceled()) return {};

  // M35: resolve the typo correction before anything looks the reading up, so
  // aggressive (the v1 auto_replace) runs dictionary lookup, conversion and
  // reranking on the corrected reading rather than patching the result afterwards.
  CandidatesResult out;
  std::string suggest_reading;
  auto typo_mode = TypoCorrectionMode::Off;
  // M55 rank and aggressive (sections 12.4 and 12.5): the reading as typed gets reading
  // hypotheses after its conversion.
  bool typo_hypotheses = false;
  // The store's personal patterns (section 12.4.1), read after typo_store_mutex_ is let go.
  std::shared_ptr<const TypoPatternIndex> pattern_index;
  // Under aggressive, the store's reading pairs (section 12.11), read the same way.
  std::shared_ptr<const TypoReadingPairHistory> reading_pair_history;
  // Section 12.9 dominant_app and the name it is compared with. Without
  // typoCorrection.recordAppName or a usable name both stay empty, and no word gets the app bonus.
  std::shared_ptr<const TypoPatternAppHistory> typo_apps;
  std::string typo_app;
  if (mixed && !mixed->secure) typo_app = TypoEventAppName(mixed->app_name);
  {
    learning::TypoLearningStore* store = nullptr;
    uint32_t min_count = 0;
    bool app_bonus = false;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      store = typo_store_;
      app_bonus = config_.typo_record_app_name;
      typo_mode = ParseTypoCorrectionMode(config_.typo_correction_mode);
      min_count = config_.typo_min_count;
    }
    // typo_store_mutex_ alone, never together with state_mutex_ (see the member
    // declaration): the store has no lock of its own and ObserveTypo mutates it.
    // M63-B section 12: a mixed reading is converted as typed, and so is a secure
    // request (typo-correction-learning-spec section 12.12.2).
    if (store && typo_mode != TypoCorrectionMode::Off && (!mixed || mixed->typo_correction)) {
      std::lock_guard<std::mutex> typo_lock(typo_store_mutex_);
      // Section 12.12.2: privacy_mode_secure, which suspends the writes, stops the correction.
      std::optional<std::string> corrected;
      if (!typo_writes_suspended_) {
        corrected = store->LookupReadingPair(requested_kana, min_count, now_epoch_sec);
        // Live conversion makes no hypothesis (below), so it does not build the index either.
        typo_hypotheses =
            !live && (!mixed || mixed->typo_hypotheses) &&
            (typo_mode == TypoCorrectionMode::Rank || typo_mode == TypoCorrectionMode::Aggressive);
        if (typo_hypotheses) pattern_index = typo_learning_cache_.Patterns(*store);
        if (typo_hypotheses && typo_mode == TypoCorrectionMode::Aggressive)
          reading_pair_history = typo_learning_cache_.ReadingPairs(*store);
        if (!app_bonus)
          typo_learning_cache_.DropApps();
        else if (typo_hypotheses && !typo_app.empty())
          typo_apps = typo_learning_cache_.Apps(*store);
      }
      if (corrected && *corrected != requested_kana) {
        if (typo_mode == TypoCorrectionMode::Aggressive) {
          // The v1 pair replaces the reading, and no hypothesis is made for it.
          out.corrected_reading = std::move(*corrected);
          typo_hypotheses = false;
        } else {
          suggest_reading = std::move(*corrected);
        }
      }
    }
  }
  // Shadows the parameter so the rest of the pipeline reads one reading.
  const std::string& kana = out.corrected_reading.empty() ? requested_kana : out.corrected_reading;

  std::shared_ptr<core::IConverter> converter;
  std::shared_ptr<core::IConverter> fallback_converter;
  EngineConfig config;
  std::string instruction_profile;
  uint64_t nll_revision{};
  bool using_model_converter = false;
  learning::AutoWordStore* auto_word_store = nullptr;
  std::vector<core::Candidate> merged;
  DictionaryCategoryMasks categories;
  // lattice-conversion-spec section 3.2; appended after the converter's candidates.
  std::vector<core::Candidate> lattice;
  std::optional<core::LatticeStatus> lattice_status;
  // user-dictionary-pos-spec section 5.2: the reading meets a conjugated user dictionary form,
  // so a request the model answers may get the path through it.
  bool user_forms_hit = false;
  std::optional<core::Candidate> user_word_path;
  // The request's own deadline (section 3.2): a lattice never runs past it.
  const std::optional<std::chrono::steady_clock::time_point> request_deadline =
      mixed ? mixed->deadline : std::nullopt;
  const auto request_time_left = [&request_deadline] {
    return !request_deadline || std::chrono::steady_clock::now() < *request_deadline;
  };
  // segment-editing-spec section 5.3: only the lattice reads a first segment's remaining reading.
  static const std::string kNoRemainingReading;
  const std::string& remaining_reading = mixed ? mixed->remaining_reading : kNoRemainingReading;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    converter = active_converter_;
    auto_word_store = auto_word_store_;
    fallback_converter = fallback_converter_;
    config = config_;
    instruction_profile = bench_instruction_profile_;
    nll_revision = nll_config_revision_;
    using_model_converter = model_converter_ && converter == model_converter_;
    // Preserve M9's explicit user word score while static layers use M53 scoring.
    RefreshDictionaryLocked();
    const bool need_categories =
        !(mixed && mixed->secure) && !tiny_reranker_privacy_secure_ &&
        (config.tiny_reranker.enabled || tiny_reranker_feature_observer_for_tests_ ||
         (mixed && mixed->capture_exposure_features));
    merged = DictionaryCandidates(dictionaries_, kana, learning::LookupMode::Exact, now_epoch_sec,
                                  32, false, config.user_word_default_score,
                                  need_categories ? &categories : nullptr);
    if (user_dict_ && user_dictionary_enabled_) {
      auto words = user_dict_->Lookup(kana);
      merged.reserve(merged.size() + words.size());
      for (const auto& w : words) {
        core::Candidate c;
        c.surface = w.word;
        c.reading = w.ruby;
        c.score = w.value.value_or(config.user_word_default_score);
        c.source = core::CandidateSource::UserDictionary;
        c.debug_info = "user-dict";
        c.rerank_signals.dictionary_score = c.score;
        c.rerank_signals.candidate_length = core::ComputeCandidateLength(c.surface);
        c.rerank_signals.is_user_dict = true;
        merged.push_back(std::move(c));
      }
    }
    // Without the model (not loaded, failed to load, SafeMode) the lattice is built in this
    // section, under the request's cancel and deadline only.
    if (stage1_allowed && !using_model_converter && LatticeApplies(config.lattice, false) &&
        request_time_left()) {
      const auto paths =
          stage1_paths(EffectiveMaxCandidates(config.max_candidates, max_candidates));
      lattice = LatticeCandidatesLocked(kana, remaining_reading, paths,
                                        stage1_alternatives(paths, remaining_reading), cancel,
                                        request_deadline, lattice_status.emplace());
    }
    // Not for live conversion (and so not for reconversion) or another reading (DEV-2101), not
    // with the lattice switched off (lattice_core then counts as unusable), and only up to 64
    // code points. A first segment's request is searched as its own reading
    // (segment-editing-spec section 5.3: only stage 1 reads the remaining reading).
    if (lattice_allowed && config.lattice.enabled && using_model_converter && !live) {
      const auto length = CountCodepoints(kana);
      user_forms_hit =
          length && *length <= core::kMaxLatticeReading && dictionaries_.HasUserWordForms(kana);
    }
  }
  if (auto_word_store && config.dictionary.auto_words_enabled) {
    // M36-A (spec section 6). Read the store's published table outside the
    // engine state lock; a writer's crypto/disk flush never holds its table
    // mutex. Pending and rejected words are not returned.
    for (auto& w : auto_word_store->LookupConfirmed(kana)) {
      core::Candidate c;
      c.surface = std::move(w.surface);
      c.reading = std::move(w.reading);
      // Mined words never set a score; 0 would bury them under every static hit.
      c.score = w.score > 0.0 ? w.score : config.auto_word_default_score;
      c.source = core::CandidateSource::UserDictionary;
      c.debug_info = "auto-word";
      merged.push_back(std::move(c));
    }
  }
  // Section 12.5 dict_best and section 12.10 s1_strength (DEV-2150): the words of the
  // dictionaries, the user dictionary and the mined words for the reading as typed, and their
  // scores.
  std::vector<std::string> typed_words;
  std::vector<double> typed_word_scores;
  if (typo_hypotheses)
    for (const auto& c : merged) {
      typed_words.push_back(c.surface);
      typed_word_scores.push_back(c.score);
    }

  if (canceled()) return {};

  std::vector<core::Candidate> converted;
  bool convert_failed = false;
  auto conversion_deadline = std::chrono::steady_clock::now() + kModelConversionBudget;
  // M63-B section 10: the request's own deadline cuts the budget short.
  if (mixed && mixed->deadline)
    conversion_deadline = (std::min)(conversion_deadline, *mixed->deadline);
  const uint32_t effective_max_candidates =
      EffectiveMaxCandidates(config.max_candidates, max_candidates);
  const auto limited_context = TakeLastUtf8Codepoints(context, config.max_context_length);
  // Spec 6.2: the Fast lane converts with a single Zenzai beam, as live conversion does. The
  // fallback converter and the dictionary candidates keep their own limits.
  const uint32_t model_max_candidates =
      config.inference_lane == InferenceLane::Fast ? 1u : effective_max_candidates;
  std::unique_lock<std::mutex> converter_lock(converter_call_mutex_);
  const auto convert = [&](const std::shared_ptr<core::IConverter>& target, bool model,
                           std::optional<std::chrono::steady_clock::time_point> deadline) {
    const auto start = std::chrono::steady_clock::now();
    const auto emit = [&](core::EtwResult result, bool log_runtime = true) {
      if (telemetry) {
        core::EtwLogger::LogInferencePhase(
            telemetry->request_id, core::EtwPhase::Converter,
            model ? core::EtwBackend::Neural : core::EtwBackend::Kana,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count(),
            result, telemetry->client);
      }
      if (log_runtime)
        LogTracePhase(runtime_logger_, telemetry, logging::Phase::ModelInference, start,
                      result == core::EtwResult::Success     ? "ok"
                      : result == core::EtwResult::Cancelled ? "cancelled"
                                                             : "error",
                      model ? TraceBackend(config.backend) : "cpu", model);
    };
    try {
      auto values = target->Convert(
          kana, BuildContext(kana, limited_context, cancel, deadline,
                             model ? model_max_candidates : effective_max_candidates, live,
                             instruction_profile));
      auto result = canceled() ? core::EtwResult::Cancelled : core::EtwResult::Success;
      // Zenzai can absorb an exception and return kana fallback candidates.
      // Preserve that backend failure independently of the successful response.
      if (!canceled() && model) {
        const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(target.get());
        if (zenzai && zenzai->last_error()) {
          result = deadline && std::chrono::steady_clock::now() >= *deadline
                       ? core::EtwResult::Timeout
                       : core::EtwResult::Failed;
        } else if (zenzai && zenzai->last_fell_back_at_deadline()) {
          // No model candidate reached the response, but the cut-off is not a failure (DEV-1700).
          result = core::EtwResult::Timeout;
        }
      }
      emit(result);
      return values;
    } catch (...) {
      // A model exception followed by SimpleConverter fallback is one logical
      // inference sample. ETW still records the failed model attempt.
      const bool was_canceled = canceled();
      emit(was_canceled ? core::EtwResult::Cancelled : core::EtwResult::Failed,
           !model || !fallback_converter || was_canceled);
      throw;
    }
  };
  // The model converter answered with the fallback's candidates: zenzai-degraded,
  // zenzai-deadline-fallback, or an exception (lattice-conversion-spec section 3.2).
  bool model_fell_back = false;
  {
    // IConverter implementations own mutable decode state. Serialize calls to
    // that state without holding state_mutex_, so Health and model swaps remain responsive.
    try {
      converted = convert(converter, using_model_converter, conversion_deadline);
      if (canceled()) return {};
      const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(converter.get());
      if (using_model_converter && zenzai) {
        // Read under converter_call_mutex_, before another request's decode replaces it.
        const auto stats = zenzai->last_decode_stats();
        out.model_deadline_exceeded =
            zenzai->last_fell_back_at_deadline() || (stats && stats->deadline_exceeded);
        // The states behind the debug_info tags zenzai-deadline-fallback and zenzai-degraded.
        const auto error = zenzai->last_error();
        model_fell_back = zenzai->last_fell_back_at_deadline() ||
                          (error && error->rfind("zenzai-degraded:", 0) == 0);
      }
      // A cut-off before the first beam step is no evidence the model recovered, so it leaves an
      // earlier runtime error in place instead of clearing it (DEV-1700).
      if (using_model_converter && !(zenzai && zenzai->last_fell_back_at_deadline())) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        MirrorModelRuntimeErrorLocked(converter);
      }
    } catch (const std::exception&) {
      convert_failed = true;
      if (!using_model_converter || !fallback_converter) throw;
      if (canceled()) return {};
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (active_converter_ == converter) {
          model_runtime_error_ = "model conversion failed";
        }
      }
      converted = convert(fallback_converter, false, std::nullopt);
    } catch (...) {
      convert_failed = true;
      if (!using_model_converter || !fallback_converter) throw;
      if (canceled()) return {};
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (active_converter_ == converter) {
          model_runtime_error_ = "model conversion failed";
        }
      }
      converted = convert(fallback_converter, false, std::nullopt);
    }
    // Still under converter_call_mutex_: the conversion's own statistics, before the section
    // 12.16 reconversion or the M35 suggestion converts again (benchmark --decode-stats).
    if (using_model_converter)
      if (const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(converter.get()))
        out.model_decode_stats = zenzai->last_decode_stats();
  }
  // Enabled NLL retains ownership through merge so another request cannot replace
  // the conversion's runtime error or KV state before its scoring step.
  const bool nll_requested = config.nll.enabled && !live && (!mixed || mixed->nll);
  const bool nll_secure = mixed && (mixed->secure || mixed->nll_privacy_secure);
  const bool nll = nll_requested && !nll_secure;
  if (!nll) converter_lock.unlock();
  model_fell_back = using_model_converter && (model_fell_back || convert_failed);
  out.model_fell_back = model_fell_back;
  // Whether RerankNll scores this request (zenzai-inference-spec section 7.1 step 7), read under
  // converter_call_mutex_. A cut-off before the first beam step has spent the deadline NLL would
  // score under, so it skips NLL as it did while that cut-off still counted as degraded (DEV-1700).
  auto* nll_zenzai = dynamic_cast<ZenzaiModelConverter*>(converter.get());
  const bool nll_scores = nll && !convert_failed && nll_zenzai && nll_zenzai->runtime_loaded() &&
                          !nll_zenzai->last_error() && !nll_zenzai->last_fell_back_at_deadline();
  if (stage1_allowed && using_model_converter && LatticeApplies(config.lattice, !model_fell_back) &&
      request_time_left()) {
    // Section 3.2: not the converter's spent budget but 15 ms from here, within the request's
    // own deadline and under its cancel.
    auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(lattice_fallback_budget_ns_.load(std::memory_order_relaxed)));
    if (request_deadline) deadline = (std::min)(deadline, *request_deadline);
    const auto paths = stage1_paths(effective_max_candidates);
    std::lock_guard<std::mutex> lock(state_mutex_);
    lattice = LatticeCandidatesLocked(kana, remaining_reading, paths,
                                      stage1_alternatives(paths, remaining_reading), cancel,
                                      deadline, lattice_status.emplace());
  }
  // user-dictionary-pos-spec section 5.2: the model answered (it neither fell back nor threw),
  // so the path through a conjugating user dictionary word is added under the same timing as a
  // fallen-back lattice (15 ms from here, within the request's deadline and under its cancel),
  // below the model's best candidate (section 5.3). Without a Model candidate there is none.
  if (user_forms_hit && !model_fell_back && request_time_left()) {
    std::optional<double> model_best;
    for (const auto& candidate : converted)
      if (candidate.source == core::CandidateSource::Model)
        model_best = model_best ? (std::max)(*model_best, candidate.score) : candidate.score;
    if (model_best) {
      auto deadline =
          std::chrono::steady_clock::now() +
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(
              lattice_fallback_budget_ns_.load(std::memory_order_relaxed)));
      if (request_deadline) deadline = (std::min)(deadline, *request_deadline);
      std::lock_guard<std::mutex> lock(state_mutex_);
      user_word_path = UserWordPathLocked(kana, *model_best, cancel, deadline);
    }
  }
  // lattice-conversion-spec section 3.3 (stage 2, DEV-2102): a request the model answered and NLL
  // scores gets the lattice's first k paths below the model's first candidate, under the timing
  // of a fallen-back lattice. Like the path above, a first segment's request is searched as its
  // own reading.
  std::vector<core::Candidate> model_lattice;
  if (lattice_allowed && using_model_converter && !model_fell_back && nll_scores &&
      config.lattice.enabled && config.lattice.with_model && config.lattice.with_model_paths > 0 &&
      request_time_left()) {
    std::optional<double> model_best;
    std::optional<double> model_lowest;
    for (const auto& candidate : converted) {
      if (candidate.source != core::CandidateSource::Model) continue;
      model_best = model_best ? (std::max)(*model_best, candidate.score) : candidate.score;
      model_lowest = model_lowest ? (std::min)(*model_lowest, candidate.score) : candidate.score;
    }
    if (model_best) {
      auto deadline =
          std::chrono::steady_clock::now() +
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(
              lattice_fallback_budget_ns_.load(std::memory_order_relaxed)));
      if (request_deadline) deadline = (std::min)(deadline, *request_deadline);
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        model_lattice =
            LatticeCandidatesLocked(kana, kNoRemainingReading,
                                    (std::min)(config.lattice.with_model_paths,
                                               LatticePathCount(effective_max_candidates, live)),
                                    0, cancel, deadline, lattice_status.emplace());
      }
      // Just below the model's first candidate leaves the slot right under it to the path
      // through a conjugated user dictionary word; the other band starts under the model's lowest.
      const double anchor = config.lattice.with_model_band == LatticeModelBand::BelowModelBest
                                ? *model_best - kLatticeModelBandStep
                                : *model_lowest;
      for (size_t i = 0; i < model_lattice.size(); ++i) {
        model_lattice[i].score =
            (std::max)(0.1, anchor - kLatticeModelBandStep * static_cast<double>(i + 1));
        model_lattice[i].debug_info = std::string(kLatticeModelDebugPrefix) + std::to_string(i + 1);
      }
    }
  }
  // Section 3.6: each degradation of the request, by its result only (never the reading or a
  // surface). A canceled request returns nothing, so its cut-off is not one.
  const char* lattice_result = nullptr;
  if (lattice_status) {
    switch (*lattice_status) {
      case core::LatticeStatus::Failed:
        lattice_result = "failed";
        break;
      case core::LatticeStatus::Rejected:
        lattice_result = "rejected";
        break;
      case core::LatticeStatus::Aborted:
        lattice_result = canceled() ? nullptr : "aborted";
        break;
      case core::LatticeStatus::Truncated:
        lattice_result = canceled() ? nullptr : "truncated";
        break;
      case core::LatticeStatus::Complete:
      case core::LatticeStatus::Unavailable:  // Logged when lattice_core loaded.
        break;
    }
  }
  if (lattice_result && runtime_logger_) {
    runtime_logger_->Log(
        *lattice_status == core::LatticeStatus::Failed ? logging::RuntimeLogLevel::Warn
                                                       : logging::RuntimeLogLevel::Info,
        "lattice_conversion", {{"result", logging::RuntimeLogSafeText(lattice_result)}});
  }
  merged.insert(merged.end(), std::make_move_iterator(converted.begin()),
                std::make_move_iterator(converted.end()));
  // zenzai-inference-spec section 7.1 step 5: the lattice's N-best follows the converter's.
  merged.insert(merged.end(), std::make_move_iterator(lattice.begin()),
                std::make_move_iterator(lattice.end()));
  // user-dictionary-pos-spec section 5.3: before DedupMergedCandidates, like the lattice's.
  if (user_word_path) merged.push_back(std::move(*user_word_path));
  // Stage 2 adds new surfaces only: a surface another source has keeps that candidate as with
  // stage 2 off, so dropping the unscored paths after NLL gives the candidates back unchanged.
  const bool model_lattice_added = !model_lattice.empty();
  if (model_lattice_added) {
    std::unordered_set<std::string> surfaces;
    for (const auto& candidate : merged) surfaces.insert(candidate.surface);
    for (auto& candidate : model_lattice)
      if (surfaces.insert(candidate.surface).second) merged.push_back(std::move(candidate));
  }
  DedupMergedCandidates(merged);

  if (canceled()) return {};

  // The disabled/live path has no evaluation, allocation or additional logging.
  const bool trace_rerank = runtime_logger_ && runtime_logger_->enabled() && telemetry &&
                            ipc::IsValidTraceId(telemetry->trace_id);
  const auto rerank_start =
      trace_rerank ? std::optional{std::chrono::steady_clock::now()} : std::nullopt;
  if (nll_requested) {
    NllOutcome outcome;
    if (nll_secure) {
      outcome.reason = "secure_mode";
    } else {
      const auto nll_context = BuildContext(kana, limited_context, cancel, conversion_deadline,
                                            effective_max_candidates, live, instruction_profile);
      if (nll_context_observer_for_tests_) nll_context_observer_for_tests_(nll_context);
      if (nll_scores) {
        outcome = nll_rerank_for_tests_
                      ? nll_rerank_for_tests_(merged)
                      : nll_zenzai->RerankNll(kana, merged, nll_context, config.nll, nll_revision);
        std::lock_guard<std::mutex> lock(state_mutex_);
        MirrorModelRuntimeErrorLocked(converter);
      } else {
        outcome.reason = "model_not_loaded";
        outcome.targets = std::min<size_t>(
            static_cast<size_t>(ClampNllConfig(config.nll).top_k),
            static_cast<size_t>(
                std::count_if(merged.begin(), merged.end(), [](const auto& candidate) {
                  return candidate.source == core::CandidateSource::SystemDictionary ||
                         candidate.source == core::CandidateSource::Heuristic;
                })));
      }
      converter_lock.unlock();
    }
    if (canceled()) {
      if (rerank_start)
        LogTracePhase(runtime_logger_, telemetry, logging::Phase::Rerank, *rerank_start,
                      "cancelled");
      return {};
    }
    // Section 3.3: only the stage 2 paths NLL scored stay. When NLL did not apply (all or nothing,
    // neural-reranker-nll-spec section B7) it scored none, and the candidates are as without them.
    if (model_lattice_added)
      std::erase_if(merged, [](const core::Candidate& candidate) {
        return candidate.debug_info.starts_with(kLatticeModelDebugPrefix) && !NllScored(candidate);
      });
    if (runtime_logger_ && !outcome.reason.empty()) {
      if (telemetry) {
        runtime_logger_->Log(logging::RuntimeLogLevel::Info, "nll_rerank",
                             {{"request_id", telemetry->request_id},
                              {"reason", logging::RuntimeLogSafeText(outcome.reason)},
                              {"nll_targets", static_cast<uint64_t>(outcome.targets)},
                              {"nll_applied", static_cast<uint64_t>(outcome.applied)},
                              {"latency_ms", outcome.elapsed_ms}});
      } else {
        runtime_logger_->Log(logging::RuntimeLogLevel::Info, "nll_rerank",
                             {{"reason", logging::RuntimeLogSafeText(outcome.reason)},
                              {"nll_targets", static_cast<uint64_t>(outcome.targets)},
                              {"nll_applied", static_cast<uint64_t>(outcome.applied)},
                              {"latency_ms", outcome.elapsed_ms}});
      }
    }
  }

  std::vector<core::Candidate> result;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const bool secure = mixed && mixed->secure;
    const bool capture = !secure && mixed && mixed->capture_exposure_features &&
                         ExposureAllowedLocked() && !canceled();
    const auto user = !secure && !tiny_reranker_privacy_secure_ &&
                              (capture || config_.tiny_reranker.enabled ||
                               tiny_reranker_feature_observer_for_tests_)
                          ? TinyUserSignalsForCandidatesLocked(merged, now_epoch_sec, categories)
                          : std::vector<reranker::UserSignals>{};
    ObserveTinyRerankerFeaturesLocked(merged, cancel, user);
    auto batch =
        capture || (!secure && !tiny_reranker_privacy_secure_ && config_.tiny_reranker.enabled)
            ? reranker::PrepareTinyRerankerBatch(merged, user)
            : reranker::TinyRerankerBatch{};
    if (capture) {
      for (size_t i = 0; i < batch.indices.size(); ++i) {
        const auto& candidate = merged[batch.indices[i]];
        out.exposure_features.push_back(
            {candidate.surface, candidate.reading, candidate.source, batch.features[i]});
      }
    }
    ApplyTinyRerankerLocked(merged, secure, cancel, request_deadline, batch);
    result = ApplyRerankerOrRaw(kana, std::move(merged), now_epoch_sec, cancel);
  }
  if (canceled()) {
    if (rerank_start)
      LogTracePhase(runtime_logger_, telemetry, logging::Phase::Rerank, *rerank_start, "cancelled");
    return {};
  }
  // M48 tag boost acts once, on the final score after reranking
  // (docs/app-profile-spec.md section 7), and before the M35 suggestion so the
  // suggestion keeps its pinned front position.
  AssignHeuristicTags(result);
  if (tag_boosts) ApplyTagBoosts(result, *tag_boosts);
  if (rerank_start)
    LogTracePhase(runtime_logger_, telemetry, logging::Phase::Rerank, *rerank_start, "ok");

  // M55 rank and aggressive (typo-correction-learning-spec sections 12.4.4 to 12.11): the
  // dictionary word of each reading hypothesis, after the first candidate. Not for live
  // conversion, which takes the first candidate alone, nor for another reading (DEV-2101).
  // Neither the keys nor the readings are logged.
  if (typo_hypotheses && !live && lattice_allowed && !canceled() && request_time_left()) {
    const std::string_view raw_keys =
        mixed ? std::string_view(mixed->raw_keys) : std::string_view();
    const auto reading_length = CountCodepoints(kana);
    const auto key_count = CountCodepoints(raw_keys);
    TypoActivationInput activation;
    if (!result.empty()) activation.top1_score = result[0].score;
    if (result.size() > 1) activation.top2_score = result[1].score;
    for (const double score : typed_word_scores)
      activation.dictionary_best =
          (std::max)(activation.dictionary_best, TypoDictionaryHitScore(score));
    const TypoGuards guards{config.typo_min_count, config.typo_min_confidence_for_ranking,
                            config.typo_min_confidence_for_top_candidate};
    const bool activates = TypoCorrectionActivates(activation);
    // Section 12.5 strong_pat: only a pattern past the warm-up may correct a reading that does
    // not activate otherwise.
    const bool may_be_strong =
        pattern_index && pattern_index->max_accept_count() >= guards.min_count;
    // Section 12.16: longer input keeps to the v1 pairs.
    if (reading_length && *reading_length <= config.typo_hypothesis_max_reading && key_count &&
        *key_count <= config.typo_hypothesis_max_keys && (activates || may_be_strong)) {
      std::optional<TypoPatternLookup> lookup;
      correction::TypoCorrectionOptions options;
      if (pattern_index) {
        lookup.emplace(*pattern_index, now_epoch_sec, guards, typo_apps.get(), typo_app);
        options.personalized = &*lookup;
      }
      const auto hypotheses = correction::GenerateReadingHypotheses({kana, raw_keys}, options);
      // The strongest of the typed reading's words that share the first candidate's surface (a
      // dictionary word, the user's and a mined one may all write it).
      double top1_strength = 0.0;
      if (!result.empty())
        for (size_t i = 0; i < typed_words.size(); ++i)
          if (typed_words[i] == result.front().surface)
            top1_strength = (std::max)(top1_strength, TypoDictionaryHitScore(typed_word_scores[i]));
      std::vector<TypoHypothesisWord> words;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (const auto& hypothesis : hypotheses) {
          if (hypothesis.source != correction::HypothesisSource::TypoCorrection) continue;
          // The v1 pair's reading already has its suggestion at the front.
          if (hypothesis.reading == suggest_reading) continue;
          if (canceled() || !request_time_left()) break;
          TypoHypothesisWord word;
          word.evidence.confidence = hypothesis.confidence;
          if (lookup && hypothesis.personalized) {
            word.evidence.pattern = lookup->History(hypothesis.pattern_id);
            word.evidence.app_confidence = lookup->AppConfidence(hypothesis.pattern_id);
          }
          word.evidence.reading_pair_accepted =
              reading_pair_history && reading_pair_history->Accepted(kana, hypothesis.reading);
          if (!activates && !IsStrongTypoPattern(word.evidence, guards)) continue;
          // Section 12.4.4 (DEV-2149 plan a): the reading's best dictionary word, or nothing.
          auto found = DictionaryCandidates(
              dictionaries_, hypothesis.reading, learning::LookupMode::Exact, now_epoch_sec, 1,
              user_dictionary_enabled_, config.user_word_default_score);
          if (found.empty()) continue;
          word.candidate = std::move(found.front());
          word.candidate.debug_info = kTypoCorrectionMark;
          word.candidate.rerank_signals.typo_confidence = word.evidence.confidence;
          word.candidate.rerank_signals.is_typo_corrected = true;
          word.evidence.reading_similarity =
              TypoReadingSimilarity(hypothesis.edit_distance, *reading_length,
                                    CountCodepoints(hypothesis.reading).value_or(*reading_length));
          if (mixed && mixed->capture_typo_words && hypothesis.typo_type) {
            if (auto pattern = AbstractCorrectionEdits(hypothesis.edits)) {
              out.typo_words.push_back(
                  {word.candidate.surface, hypothesis.reading, word.candidate.source,
                   std::move(pattern->observed), std::move(pattern->intended),
                   std::string(correction::TypoTypeName(*hypothesis.typo_type))});
            }
          }
          words.push_back(std::move(word));
        }
      }
      // Where PlaceTypoHypothesisWords put the frame's first word: after the first candidate, or
      // at the front when the conversion had none, and never an aggressive lead.
      std::optional<size_t> frame_head;
      bool placed_lead = false;
      // Whether the request's one reconversion went to an aggressive lead's reading.
      bool lead_took_reconversion = false;
      // Section 12.16: one conversion of `reading` for its first candidate; empty when it failed.
      const auto reconvert = [&](const std::string& reading) {
        // As for the v1 suggestion below: the converter that did not fail, a fresh budget.
        const auto& again_converter =
            convert_failed && fallback_converter ? fallback_converter : converter;
        auto again_deadline = std::chrono::steady_clock::now() + kModelConversionBudget;
        if (request_deadline) again_deadline = (std::min)(again_deadline, *request_deadline);
        std::vector<core::Candidate> again;
        std::lock_guard<std::mutex> again_lock(converter_call_mutex_);
        try {
          // Only the first candidate is read, so Zenzai decodes a single beam (DEV-2234), with
          // the instruction profile the conversion above used.
          again = again_converter->Convert(
              reading, BuildContext(reading, limited_context, cancel, again_deadline, 1, live,
                                    instruction_profile));
          // Zenzai answering with its fallback's candidates (zenzai-degraded,
          // zenzai-deadline-fallback) or with a beam the deadline cut short (unfinished) is a
          // failed reconversion: the frame stays as it is rather than show such a candidate
          // under the correction's mark.
          if (const auto* zenzai =
                  dynamic_cast<const ZenzaiModelConverter*>(again_converter.get())) {
            const auto error = zenzai->last_error();
            const auto stats = zenzai->last_decode_stats();
            if (zenzai->last_fell_back_at_deadline() || (stats && stats->deadline_exceeded) ||
                (error && error->rfind("zenzai-degraded:", 0) == 0))
              again.clear();
          }
        } catch (...) {
          // A failed conversion leaves the frame as it is rather than fail the query.
          again.clear();
        }
        return again;
      };
      if (!canceled()) {
        const bool suggestions_only = mixed && mixed->typo_hypotheses_suggestions_only;
        // A code profile's frame must follow a candidate that survives the final filters.
        if (suggestions_only && !words.empty())
          DropUnusableConversionCandidates(result, requested_kana, mixed->english_ranges);
        // neural-reranker-nll-spec section B13: NLL reorders the best typo_score words, after the
        // lead is chosen and before the frame is placed and its first reading converted again.
        // Off (HYP_NLL_ENABLED, or a request that did not opt in) it does nothing, unless the
        // bench observes. Neither the readings nor the surfaces are logged.
        const auto& hyp_nll = config.typo_hypothesis_nll;
        // copilot-pc-backend-spec section 6.2: the Fast lane runs no pass over Zenzai's one.
        const bool hyp_nll_on = hyp_nll.enabled && mixed && mixed->typo_hypothesis_nll &&
                                config.inference_lane != InferenceLane::Fast;
        std::optional<std::vector<size_t>> hyp_nll_order;
        if (!words.empty() && (hyp_nll_on || typo_hypothesis_nll_observer_)) {
          const auto plan = PlanTypoHypothesisNll(
              result, words, typo_mode, top1_strength, guards, config.typo_max_reading_hypotheses,
              suggestions_only, std::clamp<uint32_t>(hyp_nll.top_n, 1, 16));
          TypoHypothesisNllObservation observed;
          if (!hyp_nll_on) observed.reason = "disabled";
          const auto hyp_nll_start = std::chrono::steady_clock::now();
          std::vector<double> hyp_nll_scores;
          if (hyp_nll_on && nll_secure) {
            // Section B10 and DEV-2227: as NLL rerank, never under a secure request or Host.
            observed.reason = "secure_mode";
          } else if (hyp_nll_on && plan.targets.size() < 2) {
            observed.reason = "no_target";
          } else if (hyp_nll_on) {
            auto deadline = hyp_nll_start + std::chrono::milliseconds(
                                                std::clamp<int32_t>(hyp_nll.budget_ms, 5, 60));
            if (request_deadline) deadline = (std::min)(deadline, *request_deadline);
            const auto expired = [&] { return std::chrono::steady_clock::now() >= deadline; };
            std::vector<std::string> surfaces;
            for (const auto index : plan.targets)
              surfaces.push_back(words[index].candidate.surface);
            // Section B8 model_not_loaded: the request was not converted by a loaded Zenzai.
            // Whether Zenzai converted it is known without the lock; whether it is still loaded is
            // not.
            const bool zenzai_converted = typo_hypothesis_nll_for_tests_ ||
                                          (using_model_converter && !model_fell_back && nll_zenzai);
            std::optional<std::lock_guard<std::mutex>> hyp_nll_lock;
            if (zenzai_converted) hyp_nll_lock.emplace(converter_call_mutex_);
            if (!zenzai_converted ||
                (!typo_hypothesis_nll_for_tests_ && !nll_zenzai->runtime_loaded())) {
              observed.reason = "model_not_loaded";
            } else if (expired()) {
              // Waiting for the converter spent the budget: nothing is scored.
              observed.reason = "budget_exceeded";
            } else {
              const auto score = [&](const std::string& reading,
                                     std::span<const std::string> scored) {
                const auto context =
                    BuildContext(reading, limited_context, cancel, deadline,
                                 effective_max_candidates, false, instruction_profile);
                return typo_hypothesis_nll_for_tests_
                           ? typo_hypothesis_nll_for_tests_(reading, scored, context)
                           : nll_zenzai->EvaluateNllForValidation(reading, scored, context);
              };
              try {
                if (hyp_nll.prompt == TypoHypothesisNllPrompt::TypedReading) {
                  hyp_nll_scores = score(kana, surfaces).scores;
                } else {
                  for (size_t i = 0; i < surfaces.size(); ++i) {
                    const auto scores =
                        score(words[plan.targets[i]].candidate.reading, {&surfaces[i], 1}).scores;
                    if (scores.size() != 1) throw std::runtime_error("hypothesis nll count");
                    hyp_nll_scores.push_back(scores.front());
                  }
                }
                if (hyp_nll_scores.size() != surfaces.size())
                  throw std::runtime_error("hypothesis nll count");
                // Section B7: all or nothing, the scoring included.
                if (expired()) observed.reason = "budget_exceeded";
              } catch (...) {
                observed.reason = expired() ? "budget_exceeded" : "infer_error";
              }
            }
          }
          if (hyp_nll_on && observed.reason.empty() && !canceled()) {
            if (auto reordered = ReorderTypoHypothesisTargets(plan, hyp_nll_scores)) {
              hyp_nll_order = TypoHypothesisNllOrder(plan, *reordered);
              observed.reordered = std::move(*reordered);
              observed.reason = "applied";
            } else {
              observed.reason = "invalid_score";
            }
          }
          observed.latency_ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - hyp_nll_start)
                                    .count();
          // A cancelled request is neither logged nor observed, as NLL rerank's.
          if (!canceled() && !observed.reason.empty()) {
            if (hyp_nll_on && runtime_logger_) {
              uint64_t moved = 0;
              for (size_t i = 0; i < observed.reordered.size(); ++i)
                if (observed.reordered[i] != plan.targets[i]) ++moved;
              const auto targets = static_cast<uint64_t>(plan.targets.size());
              if (telemetry) {
                runtime_logger_->Log(logging::RuntimeLogLevel::Info, "typo_hyp_nll",
                                     {{"request_id", telemetry->request_id},
                                      {"reason", logging::RuntimeLogSafeText(observed.reason)},
                                      {"targets", targets},
                                      {"reordered", moved},
                                      {"latency_ms", observed.latency_ms}});
              } else {
                runtime_logger_->Log(logging::RuntimeLogLevel::Info, "typo_hyp_nll",
                                     {{"reason", logging::RuntimeLogSafeText(observed.reason)},
                                      {"targets", targets},
                                      {"reordered", moved},
                                      {"latency_ms", observed.latency_ms}});
              }
            }
            if (typo_hypothesis_nll_observer_) {
              // `reordered` as positions of `words`, which follow the typo_score order.
              std::vector<size_t> position(words.size());
              for (size_t i = 0; i < plan.order.size(); ++i) position[plan.order[i]] = i;
              const auto has = [](const std::vector<size_t>& list, size_t index) {
                return std::find(list.begin(), list.end(), index) != list.end();
              };
              for (const auto index : plan.order) {
                const auto& surface = words[index].candidate.surface;
                observed.words.push_back(
                    {words[index].candidate.reading,
                     std::any_of(result.begin(), result.end(),
                                 [&](const core::Candidate& c) { return c.surface == surface; }),
                     plan.lead == index, has(plan.eligible, index), has(plan.targets, index)});
              }
              for (auto& index : observed.reordered) index = position[index];
              typo_hypothesis_nll_observer_(observed);
            }
          }
        }
        const bool had_candidates = !result.empty();
        // Section 12.16 (DEV-2406): the typed reading's conversion candidates, before the
        // correction's words join them. A lead's reconversion that writes one of them withdraws.
        std::vector<std::string> conversion_surfaces;
        if (typo_mode == TypoCorrectionMode::Aggressive)
          for (const auto& candidate : result) conversion_surfaces.push_back(candidate.surface);
        frame_head =
            PlaceTypoHypothesisWords(result, std::move(words), typo_mode, top1_strength, guards,
                                     config.typo_max_reading_hypotheses, suggestions_only,
                                     &placed_lead, hyp_nll_order ? &*hyp_nll_order : nullptr);
        if (placed_lead) {
          for (auto& word : out.typo_words)
            word.first =
                word.surface == result.front().surface && word.reading == result.front().reading;
        }
        // Section 12.16 (DEV-2406): the request's one reconversion goes to the lead's reading.
        // Its first candidate leads, under the correction's mark, and the lead's dictionary word
        // follows the conversion's first candidate. A failed or kana-only reconversion, or one
        // that writes any of the typed reading's conversion candidates, withdraws the lead: the
        // conversion's first candidate stays first and the dictionary word follows it. Committing
        // such a surface means the typed reading, and recording it as the correction's accept
        // would feed the reading pair's history back into the lead.
        if (placed_lead && !canceled()) {
          lead_took_reconversion = true;
          const std::string reading = result.front().reading;
          const std::string lead_surface = result.front().surface;
          auto again = request_time_left() ? reconvert(reading) : std::vector<core::Candidate>{};
          const bool withdraw = canceled() || again.empty() || again.front().surface.empty() ||
                                !KanaSurfaceReading(again.front().surface).empty() ||
                                std::find(conversion_surfaces.begin(), conversion_surfaces.end(),
                                          again.front().surface) != conversion_surfaces.end();
          auto old_lead = std::move(result.front());
          result.erase(result.begin());
          const auto after_top1 = result.begin() + (had_candidates && !result.empty() ? 1 : 0);
          if (withdraw) {
            result.insert(after_top1, std::move(old_lead));
            placed_lead = false;
            for (auto& word : out.typo_words) word.first = false;
          } else if (again.front().surface == lead_surface) {
            // The reconversion wrote the lead's own surface: the lead stays as it was.
            result.insert(result.begin(), std::move(old_lead));
          } else {
            auto candidate = std::move(again.front());
            candidate.reading = reading;
            candidate.debug_info = kTypoCorrectionMark;
            candidate.description.clear();
            // PlaceTypoHypothesisWords gave the lead the first candidate's score.
            candidate.score = old_lead.score;
            candidate.rerank_signals.typo_confidence = old_lead.rerank_signals.typo_confidence;
            candidate.rerank_signals.is_typo_corrected = true;
            candidate.rerank_signals.candidate_length =
                core::ComputeCandidateLength(candidate.surface);
            const auto word =
                std::find_if(out.typo_words.begin(), out.typo_words.end(), [&](const auto& item) {
                  return item.surface == lead_surface && item.reading == reading;
                });
            if (word != out.typo_words.end()) {
              auto again_word = *word;
              word->first = false;
              again_word.surface = candidate.surface;
              again_word.source = candidate.source;
              again_word.first = true;
              out.typo_words.push_back(std::move(again_word));
            }
            result.insert(after_top1, std::move(old_lead));
            // Not a conversion candidate (that withdrew), but another reading's word may write it.
            std::erase_if(result, [&](const core::Candidate& existing) {
              return existing.surface == candidate.surface;
            });
            result.insert(result.begin(), std::move(candidate));
          }
          // Keep to typo_max_reading_hypotheses words, the lead included.
          size_t marked = 0;
          for (size_t i = 0; i < result.size();) {
            if (result[i].debug_info == kTypoCorrectionMark &&
                ++marked > config.typo_max_reading_hypotheses) {
              result.erase(result.begin() + static_cast<std::ptrdiff_t>(i));
              continue;
            }
            ++i;
          }
        }
      }
      // Section 12.16 (DEV-2150 plan X): convert the reading of the frame's first word once and
      // put that conversion's first candidate before it, with its reading and label, unless the
      // candidate is shown already (the word itself, say) or is written in kana alone, the kana
      // of a wrong reading.
      if (!canceled() && request_time_left() && frame_head && !lead_took_reconversion) {
        const auto at = *frame_head;
        const auto head = result.begin() + static_cast<std::ptrdiff_t>(at);
        const std::string reading = head->reading;
        auto again = reconvert(reading);
        if (!canceled() && !again.empty() && !again.front().surface.empty() &&
            KanaSurfaceReading(again.front().surface).empty() &&
            std::none_of(result.begin(), result.end(), [&](const core::Candidate& existing) {
              return existing.surface == again.front().surface;
            })) {
          auto& candidate = again.front();
          candidate.reading = reading;
          candidate.debug_info = kTypoCorrectionMark;
          candidate.description = head->description;
          candidate.score = head->score;
          candidate.rerank_signals.typo_confidence = head->rerank_signals.typo_confidence;
          candidate.rerank_signals.is_typo_corrected = head->rerank_signals.is_typo_corrected;
          candidate.rerank_signals.candidate_length =
              core::ComputeCandidateLength(candidate.surface);
          const auto word =
              std::find_if(out.typo_words.begin(), out.typo_words.end(), [&](const auto& item) {
                return item.surface == head->surface && item.reading == reading;
              });
          if (word != out.typo_words.end()) {
            auto again_word = *word;
            again_word.surface = candidate.surface;
            again_word.source = candidate.source;
            again_word.first = false;
            out.typo_words.push_back(std::move(again_word));
          }
          result.insert(result.begin() + static_cast<std::ptrdiff_t>(at), std::move(candidate));
          // Keep to typo_max_reading_hypotheses words, a lead included, as placed above.
          size_t marked = 0;
          for (size_t i = 0; i < result.size(); ++i) {
            if (result[i].debug_info != kTypoCorrectionMark) continue;
            if (++marked > config.typo_max_reading_hypotheses) {
              result.erase(result.begin() + static_cast<std::ptrdiff_t>(i));
              break;
            }
          }
        }
      }
    }
  }

  // M35 suggest: convert the corrected reading too and put its best candidate at
  // the front, marked, while the candidates for what the user actually typed
  // stay in place below it. Injecting after reranking keeps the position
  // deterministic instead of letting the score comparison bury the suggestion.
  //
  // Skipped for live conversion: that path runs on every keystroke, and doubling
  // the conversion work there to offer a correction the user has not asked to
  // see is the wrong trade.
  if (!suggest_reading.empty() && !live && !canceled()) {
    // The primary conversion may have thrown and fallen back. Reusing the
    // converter that just failed would only hit the same exception and discard
    // the suggestion, so follow the fallback.
    const auto& suggest_converter =
        convert_failed && fallback_converter ? fallback_converter : converter;
    // A fresh budget: the deadline above was consumed by the primary
    // conversion, so passing it again would time this one out before it starts.
    const auto suggest_deadline = std::chrono::steady_clock::now() + kModelConversionBudget;
    std::vector<core::Candidate> suggestions;
    {
      std::lock_guard<std::mutex> suggest_lock(converter_call_mutex_);
      try {
        suggestions = suggest_converter->Convert(
            suggest_reading, BuildContext(suggest_reading, limited_context, cancel,
                                          suggest_deadline, effective_max_candidates, live));
      } catch (...) {
        // A failed suggestion is not worth failing the query the user asked for.
        suggestions.clear();
      }
    }
    for (auto& suggestion : suggestions) {
      // DEV-2149 decision 5: a word of the conversion hides the suggestion, while a reading
      // hypothesis's word of the same surface, read from another reading, gives way to it.
      const bool already_shown =
          std::any_of(result.begin(), result.end(), [&](const core::Candidate& existing) {
            return existing.surface == suggestion.surface &&
                   existing.debug_info != kTypoCorrectionMark;
          });
      if (already_shown) continue;
      result.erase(std::remove_if(result.begin(), result.end(),
                                  [&](const core::Candidate& existing) {
                                    return existing.surface == suggestion.surface;
                                  }),
                   result.end());
      suggestion.reading = suggest_reading;
      suggestion.debug_info = kTypoCorrectionMark;
      result.insert(result.begin(), std::move(suggestion));
      break;
    }
  }

  if (effective_max_candidates > 0 && result.size() > effective_max_candidates) {
    result.resize(effective_max_candidates);
  }
  std::erase_if(out.typo_words, [&](const auto& word) {
    return std::none_of(result.begin(), result.end(), [&](const auto& candidate) {
      return candidate.debug_info == kTypoCorrectionMark && candidate.surface == word.surface &&
             candidate.reading == word.reading && candidate.source == word.source;
    });
  });
  out.candidates = std::move(result);
  return out;
}

std::string InferenceEngine::ReverseConvert(const std::string& surface, uint64_t now_epoch_sec) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  RefreshDictionaryLocked();
  learning::LookupContext context;
  context.now_epoch_sec = now_epoch_sec;
  context.user_word_default_score = config_.user_word_default_score;
  if (const auto entry = dictionaries_.ReverseLookup(surface, context)) {
    return entry->normalized_reading;
  }
  // A composite surface or a word outside the bundled static layers is usually
  // known only through the commit that learned it.
  if (store_) {
    if (auto learned = store_->ReverseLookup(surface, now_epoch_sec); !learned.empty()) {
      return learned;
    }
  }
  return KanaSurfaceReading(surface);
}

std::vector<core::Candidate> InferenceEngine::QueryPredictions(
    const std::string& kana, const std::string& context, uint64_t now_epoch_sec,
    const std::atomic<bool>* cancel, const InferenceTelemetry* telemetry) {
  const auto canceled = [cancel] { return cancel && cancel->load(std::memory_order_relaxed); };
  if (canceled()) return {};
  std::shared_ptr<core::IConverter> converter;
  uint32_t max_context_length = 0;
  BackendKind backend = BackendKind::Cpu;
  bool neural = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    converter = active_converter_;
    max_context_length = config_.max_context_length;
    backend = config_.backend;
    neural = model_converter_ && converter == model_converter_;
  }
  std::vector<core::Candidate> candidates;
  const bool tracing = runtime_logger_ && runtime_logger_->enabled() && telemetry &&
                       ipc::IsValidTraceId(telemetry->trace_id);
  std::optional<std::chrono::steady_clock::time_point> inference_start;
  {
    std::lock_guard<std::mutex> converter_lock(converter_call_mutex_);
    if (canceled()) return {};
    if (tracing) inference_start = std::chrono::steady_clock::now();
    candidates = converter->PredictNext(
        kana, BuildContext(kana, TakeLastUtf8Codepoints(context, max_context_length), cancel));
  }
  if (inference_start)
    LogTracePhase(runtime_logger_, telemetry, logging::Phase::ModelInference, *inference_start,
                  canceled() ? "cancelled" : "ok", neural ? TraceBackend(backend) : "cpu", neural);
  if (canceled()) return {};
  const auto rerank_start =
      tracing ? std::optional{std::chrono::steady_clock::now()} : std::nullopt;
  const auto rerank_canceled = [&] {
    if (!canceled()) return false;
    if (rerank_start)
      LogTracePhase(runtime_logger_, telemetry, logging::Phase::Rerank, *rerank_start, "cancelled");
    return true;
  };
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (rerank_canceled()) return {};
  RefreshDictionaryLocked();
  if (rerank_canceled()) return {};
  DictionaryCategoryMasks categories;
  const bool use_signals =
      !tiny_reranker_privacy_secure_ &&
      (config_.tiny_reranker.enabled || tiny_reranker_feature_observer_for_tests_);
  auto dictionary_predictions = DictionaryCandidates(
      dictionaries_, kana, learning::LookupMode::PredictivePrefix, now_epoch_sec, 32, true,
      config_.user_word_default_score, use_signals ? &categories : nullptr);
  const auto dictionary_user = use_signals ? TinyUserSignalsForCandidatesLocked(
                                                 dictionary_predictions, now_epoch_sec, categories)
                                           : std::vector<reranker::UserSignals>{};
  const auto prediction_user =
      use_signals ? TinyUserSignalsForCandidatesLocked(candidates, now_epoch_sec, categories)
                  : std::vector<reranker::UserSignals>{};
  ObserveTinyRerankerFeaturesLocked(dictionary_predictions, cancel, dictionary_user);
  ObserveTinyRerankerFeaturesLocked(candidates, cancel, prediction_user);
  LogTinyRerankOutcome(tiny_reranker_.ApplyPredictionBatches(dictionary_predictions, candidates,
                                                             tiny_reranker_privacy_secure_, cancel,
                                                             dictionary_user, prediction_user));
  dictionary_predictions =
      ApplyRerankerOrRaw(kana, std::move(dictionary_predictions), now_epoch_sec, cancel);
  if (rerank_canceled()) return {};
  candidates = ApplyRerankerOrRaw(kana, std::move(candidates), now_epoch_sec, cancel);
  if (rerank_canceled()) return {};
  if (rerank_start)
    LogTracePhase(runtime_logger_, telemetry, logging::Phase::Rerank, *rerank_start, "ok");

  std::vector<core::Candidate> merged;
  merged.reserve(kPredictionDisplayLimit);
  if (store_ && config_.prediction_learning_max_entries > 0) {
    const size_t learning_limit =
        std::min(config_.prediction_learning_max_entries, kPredictionDisplayLimit - 2);
    const auto lookup = store_->LookupPrefix(kana, learning_limit,
                                             config_.prediction_learning_min_score, now_epoch_sec);
    if (canceled()) return {};
    for (const auto& match : lookup.matches) {
      if (canceled()) return {};
      if (match.reading == kana) continue;
      const bool duplicate = std::any_of(merged.begin(), merged.end(), [&](const auto& item) {
        return item.surface == match.surface;
      });
      if (!duplicate) {
        merged.push_back({match.surface, match.reading, match.score,
                          core::CandidateSource::Learning, "learning-prefix"});
      }
      if (merged.size() == kPredictionDisplayLimit) break;
    }
  }
  auto append = [&](std::vector<core::Candidate>& source, size_t limit) {
    size_t added = 0;
    for (auto& candidate : source) {
      if (canceled()) return;
      if (merged.size() == kPredictionDisplayLimit || added == limit) break;
      if (candidate.surface.empty()) continue;
      const bool duplicate = std::any_of(merged.begin(), merged.end(), [&](const auto& item) {
        return item.surface == candidate.surface;
      });
      if (!duplicate) {
        merged.push_back(std::move(candidate));
        candidate.surface.clear();
        ++added;
      }
    }
  };
  append(candidates, 2);
  if (canceled()) return {};
  append(dictionary_predictions, 2);
  if (canceled()) return {};
  append(candidates, kPredictionDisplayLimit);
  // The display/dictionary quotas can stop append before a duplicate is visited.
  // Fill tags from every retrieved dictionary entry without changing provenance,
  // score or the source-specific prediction order. Moved entries are already in
  // merged with their tags; their empty surfaces cannot match here.
  for (auto& candidate : merged) {
    for (const auto& dictionary_candidate : dictionary_predictions) {
      if (candidate.surface == dictionary_candidate.surface)
        PreserveTechnicalTag(candidate, dictionary_candidate);
    }
  }
  AssignHeuristicTags(merged);
  return canceled() ? std::vector<core::Candidate>{} : std::move(merged);
}

std::vector<core::Candidate> InferenceEngine::QueryCorrections(const std::string& kana,
                                                               const std::string& context,
                                                               const std::string& rejected_surface,
                                                               uint64_t now_epoch_sec) {
  std::shared_ptr<core::IConverter> converter;
  uint32_t max_context_length = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    converter = active_converter_;
    max_context_length = config_.max_context_length;
  }
  auto conversion_context = BuildContext(kana, TakeLastUtf8Codepoints(context, max_context_length));
  conversion_context.rejected_surfaces.push_back(rejected_surface);
  core::CorrectionHint hint;
  hint.rejected_surface = rejected_surface;
  hint.intent = "user_rejection";
  std::vector<core::Candidate> candidates;
  {
    std::lock_guard<std::mutex> converter_lock(converter_call_mutex_);
    candidates = converter->Correct(kana, hint, conversion_context);
  }
  std::lock_guard<std::mutex> lock(state_mutex_);
  const bool use_signals =
      !tiny_reranker_privacy_secure_ &&
      (config_.tiny_reranker.enabled || tiny_reranker_feature_observer_for_tests_);
  const auto user = use_signals ? TinyUserSignalsForCandidatesLocked(candidates, now_epoch_sec)
                                : std::vector<reranker::UserSignals>{};
  ObserveTinyRerankerFeaturesLocked(candidates, nullptr, user);
  const auto batch = use_signals ? reranker::PrepareTinyRerankerBatch(candidates, user)
                                 : reranker::TinyRerankerBatch{};
  ApplyTinyRerankerLocked(candidates, false, nullptr, {}, batch);
  return ApplyRerankerOrRaw(kana, std::move(candidates), now_epoch_sec);
}

AiTransformResult InferenceEngine::TransformLocal(const AiTransformRequest& request,
                                                  const std::atomic<bool>* cancel,
                                                  AiDeadline deadline) {
  std::shared_ptr<core::IConverter> converter;
  {
    std::lock_guard lock(state_mutex_);
    // The dictionary fallback is not a local AI backend.
    if (!model_loaded_ || request.task == AiTask::Lint) return {false, {}, AiErrorClass::Disabled};
    // Every local task sends an instruction profile, which a format without [PROF] cannot carry.
    const auto* zenzai = dynamic_cast<const ZenzaiModelConverter*>(model_converter_.get());
    if (zenzai && !ZenzaiPromptFormatUsesInstructionProfile(zenzai->info().prompt_format))
      return {false, {}, AiErrorClass::Disabled};
    converter = active_converter_;
  }
  core::ConversionContext context;
  context.cancel = cancel;
  context.deadline = deadline;
  context.max_candidates = 1;
  context.preceding_text = TakeLastUtf8Codepoints(request.left_context, 128);
  context.instruction_profile =
      request.task == AiTask::Cleanup
          ? "入力の誤字を補正し、意味を変えず自然な日本語に整える。生ローマ字: " +
                request.raw_romaji
      : request.mode == "translate" ? "英語に翻訳する。"
      : request.mode == "summarize" ? "簡潔に要約する。"
      : request.mode == "free"      ? request.prompt
                                    : "自然な日本語に書き直す。";
  context.instruction_profile +=
      request.auto_punctuation ? "。必要な句読点を補う。" : "。入力にない句読点を追加しない。";
  std::lock_guard lock(converter_call_mutex_);
  if (cancel && cancel->load()) return {false, {}, AiErrorClass::Canceled};
  if (std::chrono::steady_clock::now() >= deadline) return {false, {}, AiErrorClass::Timeout};
  std::string result;
  for (const auto& chunk : core::SplitBatchConversion(request.text)) {
    if (cancel && cancel->load()) return {false, {}, AiErrorClass::Canceled};
    if (std::chrono::steady_clock::now() >= deadline) return {false, {}, AiErrorClass::Timeout};
    const auto candidates = converter->Convert(chunk, context);
    if (candidates.empty() || candidates.front().surface.empty() ||
        candidates.front().source != core::CandidateSource::Model)
      return {false, {}, AiErrorClass::Parse};
    result += candidates.front().surface;
    context.preceding_text =
        TakeLastUtf8Codepoints(context.preceding_text + candidates.front().surface, 128);
  }
  return {true, std::move(result), AiErrorClass::None};
}

bool InferenceEngine::CommitSegmentsObservation(
    const ipc::CommitSegmentsObservationRequest& request, uint64_t now_epoch_sec,
    const Dispatcher* connection, bool record_typo_patterns, PendingLearningSave* save) {
  PendingLearningSave own_save;
  const auto english = [](const ipc::ObservedSegment& segment) {
    return IsEnglishObservation(segment.reading, segment.chosen.tag);
  };
  // M63-B section 11: a segment committed in Japanese over the English it was
  // shown, and English typed without capitals, before any engine mutex (the
  // dictionary lookup may load the dictionary).
  std::vector<std::string> rejected;
  std::vector<std::string> released;
  for (const auto& segment : request.segments) {
    if (segment.is_auto_punctuation) continue;
    if (english(segment)) {
      for (auto& key : ReleasedEnglishKeys({segment.reading})) released.push_back(std::move(key));
    } else {
      for (auto& key : RejectedEnglishKeys(segment.shown, segment.chosen.surface))
        rejected.push_back(std::move(key));
    }
  }
  std::lock_guard history_lock(learning_history_mutex_);
  std::shared_ptr<core::IConverter> converter;
  learning::AutoWordStore* mining_store = nullptr;
  uint32_t mining_min_count = 0;
  bool mining_auto_register = false;
  bool flush_patterns = false;
  std::vector<std::pair<std::string, std::string>> mined_words;
  double alpha = 0.0;
  size_t max_records = 0;
  double min_weight = 0.0;
  {
    std::unique_lock state_lock(state_mutex_, std::defer_lock);
    std::unique_lock converter_lock(converter_call_mutex_, std::defer_lock);
    std::unique_lock typo_lock(typo_store_mutex_, std::defer_lock);
    if (connection) {
      std::lock(state_lock, converter_lock, typo_lock);
      if (health_.state() == HealthState::SafeMode) return false;
    } else {
      std::lock(state_lock, converter_lock);
    }
    if (!NoteObservationIdLocked(request.observation_id)) return false;
    auto* typo_commit = BeginTypoCommitLocked(connection, request.observation_id);
    std::vector<std::string> corrected_readings(request.segments.size());
    const auto app_name = request.app ? request.app->process_name : std::string();
    std::string left_context = request.left_context;
    alpha = config_.learning_alpha;
    max_records = config_.learning_max_records;
    min_weight = config_.learning_min_weight;
    // Each segment's left context includes the preceding committed segments.
    for (size_t i = 0; i < request.segments.size(); ++i) {
      const auto& segment = request.segments[i];
      if (!segment.is_auto_punctuation && !english(segment)) {
        const auto context_hash = learning::ContextHash(left_context);
        auto& corrected = corrected_readings[i];
        corrected = MatchTypoCommitLocked(connection, typo_commit, segment.reading, segment.chosen,
                                          segment.shown, context_hash, app_name, now_epoch_sec,
                                          record_typo_patterns, flush_patterns);
        const auto& learned_reading = corrected.empty() ? segment.reading : corrected;
        if (store_) {
          const auto event = corrected.empty() ? learning::LearningEventType::Commit
                                               : learning::LearningEventType::TypoAccept;
          store_->ObserveEvent(
              {learned_reading, segment.chosen.surface, kNoLearningApp, event, context_hash}, alpha,
              now_epoch_sec);
          core::EtwLogger::LogLearningObserve(learned_reading.size(),
                                              segment.chosen.surface.size());
        }
      }
      left_context += segment.chosen.surface;
    }
    if (typo_lock.owns_lock()) typo_lock.unlock();
    converter = active_converter_;
    const auto finish_observation = [&] {
      converter_lock.unlock();
      if (store_) NoteLearningMutationLocked(now_epoch_sec, save ? *save : own_save);
    };
    try {
      core::ConversionContext context;
      context.preceding_text = request.left_context;
      for (size_t i = 0; i < request.segments.size(); ++i) {
        const auto& segment = request.segments[i];
        if (!segment.is_auto_punctuation && !english(segment)) {
          const auto& corrected = corrected_readings[i];
          const auto& learned_reading = corrected.empty() ? segment.reading : corrected;
          if (!corrected.empty() && auto_word_store_ && config_.auto_word_mining_enabled &&
              IsMiningCandidateLocked(corrected, segment.chosen.surface) &&
              !converter->Contains(corrected, segment.chosen.surface)) {
            mining_store = auto_word_store_;
            mining_min_count = config_.auto_word_min_count;
            mining_auto_register = config_.auto_word_auto_register;
            mined_words.emplace_back(segment.chosen.surface, corrected);
          }
          converter->Commit(core::Candidate{segment.chosen.surface, learned_reading, 1.0,
                                            core::CandidateSource::UserDictionary, "commit"},
                            context);
        }
        context.preceding_text =
            core::TakeLastUtf8Codepoints(context.preceding_text + segment.chosen.surface, 128);
      }
    } catch (...) {
      finish_observation();
      throw;
    }
    finish_observation();
  }
  if (flush_patterns) (void)FlushTypoStore();
  if (mining_store) {
    for (const auto& [word, reading] : mined_words)
      mining_store->Observe(word, reading, now_epoch_sec, mining_min_count, mining_auto_register);
    NoteAutoWordChange(save ? *save : own_save, *mining_store);
  }
  // M60 section 6.4: English segments go to the English channel only.
  if (std::any_of(request.segments.begin(), request.segments.end(), english) || !rejected.empty()) {
    std::lock_guard<std::mutex> lock(english_mutex_);
    if (english_store_) {
      for (const auto& segment : request.segments) {
        if (english(segment))
          english_store_->Observe(EnglishLookupKey(segment.reading), segment.chosen.surface, alpha,
                                  now_epoch_sec);
      }
      ApplyEnglishNegativesLocked(rejected, released, now_epoch_sec, max_records, min_weight);
      NoteEnglishChange(save ? *save : own_save);
    }
  }
  return true;
}

bool InferenceEngine::IsMiningCandidateLocked(const std::string& reading,
                                              const std::string& surface) const {
  // Section 4-3 shape filters. An empty reading leaves nothing to look the word
  // up by, and reading == surface means nothing was converted.
  if (reading.empty() || surface.empty() || reading == surface) return false;

  const auto reading_points = DecodeUtf8Codepoints(reading);
  if (reading_points.size() < kMinMinedSurfaceLength) return false;
  // A reading that is not kana is not a reading.
  if (!std::all_of(reading_points.begin(), reading_points.end(), IsKanaCodepoint)) return false;

  const auto surface_points = DecodeUtf8Codepoints(surface);
  // One code point is a single kanji or a mis-commit; an over-long surface is a
  // whole sentence committed by accident.
  if (surface_points.size() < kMinMinedSurfaceLength ||
      surface_points.size() > kMaxMinedSurfaceLength) {
    return false;
  }
  // Digits are excluded conservatively: dates and counters are not new words.
  if (std::any_of(surface_points.begin(), surface_points.end(), IsDigitCodepoint)) return false;
  // Pure ASCII keeps URLs and code fragments out.
  if (std::all_of(surface_points.begin(), surface_points.end(),
                  [](char32_t c) { return c < 0x80; })) {
    return false;
  }
  // Symbols and punctuation only: nothing lexical to register.
  if (std::none_of(surface_points.begin(), surface_points.end(), IsWordCodepoint)) return false;

  // Dictionary membership. A word any layer already knows is not new.
  if (user_dict_) {
    for (const auto& word : user_dict_->Lookup(reading)) {
      if (word.word == surface) return false;
    }
  }
  if (dictionaries_.ContainsKnownWord(reading, surface)) return false;
  return true;
}

bool InferenceEngine::CommitObservation(const std::string& reading, const std::string& surface,
                                        uint64_t now_epoch_sec, const std::string& observation_id,
                                        const std::string& app_name,
                                        const std::string& left_context,
                                        const ipc::CommitObservationRequest* exposure,
                                        const std::string* payload, std::string_view client_id,
                                        const Dispatcher* connection,
                                        const ipc::CommitObservationRequest* observation,
                                        bool record_typo_patterns, PendingLearningSave* save) {
  PendingLearningSave own_save;
  std::unique_lock history_lock(learning_history_mutex_);
  const auto context_hash = learning::ContextHash(left_context);
  std::shared_ptr<core::IConverter> converter;
  learning::AutoWordStore* auto_word_store = nullptr;
  uint32_t auto_word_min_count = 0;
  bool auto_word_auto_register = false;
  bool flush_patterns = false;
  const char* exposure_skipped = nullptr;
  std::string corrected;
  {
    std::unique_lock state_lock(state_mutex_, std::defer_lock);
    std::unique_lock converter_lock(converter_call_mutex_, std::defer_lock);
    std::unique_lock typo_lock(typo_store_mutex_, std::defer_lock);
    if (connection) {
      std::lock(state_lock, converter_lock, typo_lock);
      if (health_.state() == HealthState::SafeMode) return false;
    } else {
      std::lock(state_lock, converter_lock);
    }
    // A resend after a pipe drop must not re-apply an observation the Host
    // already recorded, so the dedupe check gates both the learning store and
    // the converter's own commit history.
    if (!NoteObservationIdLocked(observation_id)) return false;
    auto* typo_commit = BeginTypoCommitLocked(connection, observation_id);
    if (observation) {
      corrected = MatchTypoCommitLocked(connection, typo_commit, reading, observation->chosen,
                                        observation->shown, context_hash, app_name, now_epoch_sec,
                                        record_typo_patterns, flush_patterns);
    }
    if (typo_lock.owns_lock()) typo_lock.unlock();
    const auto& effective_reading = corrected.empty() ? reading : corrected;
    if (store_) {
      const auto event = corrected.empty() ? learning::LearningEventType::Commit
                                           : learning::LearningEventType::TypoAccept;
      store_->ObserveEvent({effective_reading, surface, kNoLearningApp, event, context_hash},
                           config_.learning_alpha, now_epoch_sec);
      core::EtwLogger::LogLearningObserve(effective_reading.size(), surface.size());
    }
    // M36-A: decide here, while the dictionary index is held, whether this
    // commit looks like an unknown word.
    if (auto_word_store_ && config_.auto_word_mining_enabled &&
        IsMiningCandidateLocked(effective_reading, surface)) {
      auto_word_store = auto_word_store_;
      auto_word_min_count = config_.auto_word_min_count;
      auto_word_auto_register = config_.auto_word_auto_register;
    }
    converter = active_converter_;
    // Keep the store observation and converter history in one critical section:
    // forgetting between them must not revive history after the deletion.
    // The membership question has to be answered before Commit: Commit feeds
    // Learn(), which inserts the pair into the converter's own bucket, so
    // asking afterwards would report every committed word as already known.
    const auto finish_observation = [&] {
      converter_lock.unlock();
      if (store_) NoteLearningMutationLocked(now_epoch_sec, save ? *save : own_save);
    };
    try {
      if (auto_word_store && converter->Contains(effective_reading, surface))
        auto_word_store = nullptr;
      converter->Commit(core::Candidate{surface, effective_reading, 1.0,
                                        core::CandidateSource::UserDictionary, "commit"},
                        core::ConversionContext{});
    } catch (...) {
      finish_observation();
      throw;
    }
    finish_observation();
    if (exposure && payload)
      exposure_skipped = RecordExposureLocked(*exposure, *payload, client_id);
  }
  if (flush_patterns) (void)FlushTypoStore();
  if (exposure_skipped) LogExposureSkipped(exposure_skipped);
  if (auto_word_store) {
    // Read before the save that may confirm the word (DEV-1600).
    const auto english_epoch = english_registration_epoch_.load();
    const bool promoted =
        auto_word_store->Observe(surface, corrected.empty() ? reading : corrected, now_epoch_sec,
                                 auto_word_min_count, auto_word_auto_register);
    auto& pending = save ? *save : own_save;
    NoteAutoWordChange(pending, *auto_word_store);
    // DEV-1584: a word this commit promoted to Confirmed, once that is saved.
    // IsMiningCandidateLocked keeps pure ASCII surfaces out, so this enters
    // the English dictionary only if that filter ever lets one through.
    if (promoted) {
      pending.promoted_ = surface;
      pending.english_epoch_ = english_epoch;
    }
  }
  return true;
}

// Returns false when observation_id was already applied. An empty id carries no
// dedupe information (legacy TIP), so it is always treated as new.
bool InferenceEngine::NoteObservationIdLocked(const std::string& observation_id) {
  if (observation_id.empty()) return true;
  if (!applied_observation_id_set_.insert(observation_id).second) return false;
  applied_observation_ids_.push_back(observation_id);
  while (applied_observation_ids_.size() > kMaxTrackedObservationIds) {
    applied_observation_id_set_.erase(applied_observation_ids_.front());
    applied_observation_ids_.pop_front();
  }
  return true;
}

std::optional<uint64_t> InferenceEngine::BeginTypoCapture(const Dispatcher* connection) {
  std::lock_guard lock(state_mutex_);
  if (learning_flush_stop_ || !typo_store_) return std::nullopt;
  // A typo store can supply corrections even without a kana store. Start the
  // worker on demand so those replies still expire and typo saves can run.
  if (!learning_flush_thread_.joinable()) {
    learning_flush_thread_ = std::thread([this] {
      core::ReserveCurrentThreadStack();
      LearningFlushWorker();
    });
  }
  auto [it, inserted] = typo_connections_.try_emplace(connection);
  if (inserted) it->second.generation = ++next_typo_capture_generation_;
  return it->second.generation;
}

void InferenceEngine::PublishTypoWords(const Dispatcher* connection, uint64_t generation,
                                       const std::string& reading,
                                       std::vector<CandidatesResult::TypoWord> words) {
  constexpr auto kTypoWordsLifetime = std::chrono::minutes(5);
  constexpr size_t kMaxCachedTypoReadings = 64;
  std::lock_guard lock(state_mutex_);
  const auto it = typo_connections_.find(connection);
  if (it == typo_connections_.end() || it->second.generation != generation ||
      health_.state() == HealthState::SafeMode)
    return;

  auto& candidates = it->second.candidates;
  const auto now = std::chrono::steady_clock::now();
  while (!candidates.empty() && candidates.front().expires <= now) candidates.pop_front();
  std::erase_if(candidates, [&](const auto& entry) { return entry.typed_reading == reading; });
  if (!words.empty()) {
    candidates.push_back({reading, std::move(words), now + kTypoWordsLifetime});
    if (candidates.size() > kMaxCachedTypoReadings) candidates.pop_front();
  }
  learning_flush_cv_.notify_one();
}

void InferenceEngine::ClearTypoConnection(const Dispatcher* connection) {
  std::lock_guard lock(state_mutex_);
  if (typo_connections_.erase(connection)) learning_flush_cv_.notify_one();
}

void InferenceEngine::ClearTypoLearning() {
  std::lock_guard lock(state_mutex_);
  ClearTypoLearningLocked();
}

void InferenceEngine::ClearTypoLearningLocked() {
  if (typo_connections_.empty()) return;
  typo_connections_.clear();
  learning_flush_cv_.notify_one();
}

void InferenceEngine::NoteUnlearnedTypoCommit(const Dispatcher* connection,
                                              const std::string& observation_id) {
  std::lock_guard history_lock(learning_history_mutex_);
  std::lock_guard lock(state_mutex_);
  if (!applied_observation_id_set_.contains(observation_id))
    (void)BeginTypoCommitLocked(connection, observation_id);
}

void InferenceEngine::PruneExpiredTypoWordsLocked(std::chrono::steady_clock::time_point now) {
  for (auto& [connection, state] : typo_connections_) {
    while (!state.candidates.empty() && state.candidates.front().expires <= now)
      state.candidates.pop_front();
  }
}

std::optional<std::chrono::steady_clock::time_point> InferenceEngine::TypoWordsExpiryLocked()
    const {
  std::optional<std::chrono::steady_clock::time_point> due;
  for (const auto& [connection, state] : typo_connections_) {
    if (!state.candidates.empty() && (!due || state.candidates.front().expires < *due))
      due = state.candidates.front().expires;
  }
  return due;
}

InferenceEngine::TypoCommit* InferenceEngine::BeginTypoCommitLocked(
    const Dispatcher* connection, const std::string& observation_id) {
  const auto it = typo_connections_.find(connection);
  if (it == typo_connections_.end()) return nullptr;
  auto& state = it->second;
  state.previous = std::move(state.current);
  state.current = {};
  state.current.observation_id = observation_id;
  return &state.current;
}

std::optional<int64_t> InferenceEngine::RecordTypoPatternLocked(
    const CandidatesResult::TypoWord& word, const std::string& typed_reading,
    const std::string& context_hash, const std::string& app_name, uint64_t now_epoch_sec,
    learning::TypoPatternOutcome outcome, bool record_patterns, bool& flush_patterns) {
  if (!record_patterns || !typo_store_ || config_.typo_correction_mode == "off") return {};
  learning::TypoPatternEvent event;
  event.observed_pattern = word.observed_pattern;
  event.intended_pattern = word.intended_pattern;
  event.typo_type = word.typo_type;
  event.observed_reading = typed_reading;
  event.corrected_reading = word.reading;
  event.selected_surface = word.surface;
  // Section 12.12: typoCorrection.recordAppName keeps the process name. Off,
  // the column stays NULL.
  if (config_.typo_record_app_name) event.app_name = TypoEventAppName(app_name);
  event.left_context_hash = context_hash.substr(2);  // SQLite uses hex without the 0x prefix.
  event.outcome = outcome;
  event.now_epoch_sec = now_epoch_sec;
  const auto id = typo_learning_cache_.Record(*typo_store_, event);
  if (!id) return {};

  const auto now = std::chrono::steady_clock::now();
  const auto interval = std::chrono::seconds(config_.learning_flush_interval_sec);
  const bool burst_start =
      typo_unsaved_observations_ == 0 &&
      (!last_successful_typo_save_steady_ || now - *last_successful_typo_save_steady_ >= interval);
  ++typo_unsaved_observations_;
  typo_last_observation_epoch_sec_ = now_epoch_sec;
  if (TypoSavePendingLocked()) {
    const auto every_n = config_.learning_flush_every_n;
    if (burst_start || interval == std::chrono::seconds::zero() ||
        (every_n > 0 && typo_unsaved_observations_ >= every_n)) {
      // The caller saves after releasing the conversion locks. The worker
      // also covers an observation whose converter throws after recording.
      flush_patterns = true;
      typo_flush_due_steady_ = now;
    } else if (!typo_flush_due_steady_) {
      typo_flush_due_steady_ = now + interval;
    }
    learning_flush_cv_.notify_one();
  }
  if (runtime_logger_) {
    runtime_logger_->Log(
        logging::RuntimeLogLevel::Info, "typo_pattern_event",
        {{"event_type", logging::RuntimeLogSafeText(outcome == learning::TypoPatternOutcome::Accept
                                                        ? "typo_accept"
                                                        : "typo_reject")},
         {"count", uint64_t{1}}});
  }
  return id;
}

std::string InferenceEngine::MatchTypoCommitLocked(
    const Dispatcher* connection, TypoCommit* commit, const std::string& reading,
    const ipc::CandidateField& chosen, const std::vector<ipc::CandidateField>& shown,
    const std::string& context_hash, const std::string& app_name, uint64_t now_epoch_sec,
    bool record_patterns, bool& flush_patterns) {
  if (!commit) return {};
  const auto& cache = typo_connections_.at(connection).candidates;
  const auto now = std::chrono::steady_clock::now();
  const auto reply = std::find_if(cache.begin(), cache.end(), [&](const auto& row) {
    return row.typed_reading == reading && row.expires > now;
  });
  if (reply == cache.end()) return {};

  const auto matches = [](const auto& word, const ipc::CandidateField& candidate) {
    return word.surface == candidate.surface && word.reading == candidate.reading;
  };
  const auto accepted = std::find_if(reply->words.begin(), reply->words.end(),
                                     [&](const auto& word) { return matches(word, chosen); });
  // Section 12.9.1 R1 (DEV-2406): another word of the lead's hypothesis, the same reading and
  // pattern (the dictionary word under a reconverted lead, section 12.16), takes the correction
  // the lead made, so committing it passes over nothing.
  const auto same_hypothesis = [&](const auto& word) {
    return accepted != reply->words.end() && accepted->reading == word.reading &&
           accepted->observed_pattern == word.observed_pattern &&
           accepted->intended_pattern == word.intended_pattern &&
           accepted->typo_type == word.typo_type;
  };
  if (const auto lead =
          std::find_if(reply->words.begin(), reply->words.end(),
                       [&](const auto& word) {
                         return word.first && !matches(word, chosen) && !same_hypothesis(word) &&
                                std::any_of(shown.begin(), shown.end(),
                                            [&](const auto& row) { return matches(word, row); });
                       });
      lead != reply->words.end()) {
    if (auto id = RecordTypoPatternLocked(*lead, reading, context_hash, app_name, now_epoch_sec,
                                          learning::TypoPatternOutcome::Reject, record_patterns,
                                          flush_patterns))
      commit->r1_patterns.push_back(*id);
  }
  if (accepted == reply->words.end()) return {};
  const auto id = RecordTypoPatternLocked(*accepted, reading, context_hash, app_name, now_epoch_sec,
                                          learning::TypoPatternOutcome::Accept, record_patterns,
                                          flush_patterns);
  auto committed_word = *accepted;
  if (!id) {
    committed_word.observed_pattern.clear();
    committed_word.intended_pattern.clear();
    committed_word.typo_type.clear();
  }
  commit->words.push_back({reading, std::move(committed_word), id});
  return accepted->reading;
}

std::string InferenceEngine::MatchTypoCorrectionLocked(
    const Dispatcher* connection, const std::string& reading, const std::string& surface, bool undo,
    const std::optional<std::string>& target_observation_id, const std::string& context_hash,
    const std::string& app_name, uint64_t now_epoch_sec, bool record_patterns,
    bool& flush_patterns) {
  const auto it = typo_connections_.find(connection);
  if (it == typo_connections_.end() || (!undo && !target_observation_id)) return reading;
  auto& state = it->second;
  for (auto* commit : {&state.current, &state.previous}) {
    const bool previous = commit == &state.previous;
    if (previous && !undo) break;
    if (target_observation_id && *target_observation_id != commit->observation_id) continue;
    // Backspace targets the last segment when the same pair appears twice.
    const auto matched =
        std::find_if(commit->words.rbegin(), commit->words.rend(), [&](const auto& row) {
          return !row.correction_matched && row.word.surface == surface &&
                 (!undo || row.typed_reading == reading);
        });
    if (matched == commit->words.rend()) continue;
    matched->correction_matched = true;
    if (matched->pattern_id &&
        (!previous || std::find(state.current.r1_patterns.begin(), state.current.r1_patterns.end(),
                                *matched->pattern_id) == state.current.r1_patterns.end())) {
      // R2 takes the app of the undo or reconversion, not of the commit.
      (void)RecordTypoPatternLocked(matched->word, matched->typed_reading, context_hash, app_name,
                                    now_epoch_sec, learning::TypoPatternOutcome::Reject,
                                    record_patterns, flush_patterns);
    }
    return matched->word.reading;
  }
  return reading;
}

bool InferenceEngine::CommitCorrection(const std::string& reading,
                                       const std::string& rejected_surface,
                                       const std::optional<std::string>& selected_surface,
                                       uint64_t now_epoch_sec, const std::string& observation_id,
                                       const std::string& app_name, const std::string& left_context,
                                       const ipc::CommitCorrectionRequest* exposure,
                                       const Dispatcher* connection,
                                       const std::optional<std::string>& target_observation_id,
                                       bool record_typo_patterns, PendingLearningSave* save) {
  PendingLearningSave own_save;
  std::lock_guard history_lock(learning_history_mutex_);
  const auto context_hash = learning::ContextHash(left_context);
  std::shared_ptr<core::IConverter> converter;
  const char* exposure_skipped = nullptr;
  bool flush_patterns = false;
  {
    std::unique_lock state_lock(state_mutex_, std::defer_lock);
    std::unique_lock converter_lock(converter_call_mutex_, std::defer_lock);
    std::unique_lock typo_lock(typo_store_mutex_, std::defer_lock);
    if (connection) {
      std::lock(state_lock, converter_lock, typo_lock);
      if (health_.state() == HealthState::SafeMode) return false;
    } else {
      std::lock(state_lock, converter_lock);
    }
    if (!NoteObservationIdLocked(observation_id)) return false;
    const auto rejected_reading = MatchTypoCorrectionLocked(
        connection, reading, rejected_surface, !selected_surface, target_observation_id,
        context_hash, app_name, now_epoch_sec, record_typo_patterns, flush_patterns);
    if (typo_lock.owns_lock()) typo_lock.unlock();
    if (store_) {
      if (selected_surface) {
        store_->ObserveEvent({reading, *selected_surface, kNoLearningApp,
                              learning::LearningEventType::CorrectionAccept, context_hash},
                             config_.learning_alpha, now_epoch_sec);
      }
      store_->ObserveEvent({rejected_reading, rejected_surface, kNoLearningApp,
                            learning::LearningEventType::CorrectionReject, context_hash},
                           config_.learning_alpha, now_epoch_sec);
      core::EtwLogger::LogLearningObserve(
          reading.size(), selected_surface ? selected_surface->size() : rejected_surface.size());
    }
    converter = active_converter_;
    const auto finish_observation = [&] {
      converter_lock.unlock();
      if (store_) NoteLearningMutationLocked(now_epoch_sec, save ? *save : own_save);
    };
    try {
      // An undo accepts nothing, but still persists its rejection above.
      if (selected_surface) {
        core::ConversionContext context;
        context.rejected_surfaces.push_back(rejected_surface);
        converter->Commit(
            core::Candidate{*selected_surface, reading, 1.0, core::CandidateSource::UserDictionary,
                            "correction-commit"},
            context);
      }
    } catch (...) {
      finish_observation();
      throw;
    }
    finish_observation();
    if (exposure) exposure_skipped = RecordExposureCorrectionLocked(*exposure);
  }
  if (flush_patterns) (void)FlushTypoStore();
  if (exposure_skipped) LogExposureSkipped(exposure_skipped);
  return true;
}

bool InferenceEngine::FlushLearningStore() {
  bool ok = true;
  {
    PendingLearningSave save;
    {
      // An erasure that is running ends first.
      const auto history_lock = LockHistoryWithoutLearningSave();
      const auto lock = LockWithoutLearningSave();
      (void)BeginLearningSaveLocked(save);
    }
    ok = CompleteLearningSave(save, learning::kTransientFileRetryBudget);
  }
  {
    std::lock_guard history_lock(learning_history_mutex_);
    ok = FlushTypoStore() && ok;
  }
  ok = SaveEnglishStore(learning::kTransientFileRetryBudget) && ok;
  return SaveAutoWordStore() && ok;
}

bool InferenceEngine::SaveTypoStoreLocked() {
  // The detached deletion snapshot includes the pending observations. Writing
  // the published DB here could overwrite that snapshot before publication.
  if (typo_deletion_writing_) return true;
  // Suspension stops new learning, so observations already in memory still
  // follow the regular save path (typo-correction-learning-spec section 12.12.2).
  if (!typo_store_ || typo_unsaved_observations_ == 0) return true;
  // A store that could not be loaded stops saving until the Host restarts
  // (typo-correction-learning-spec section 12.8); typo_store_load reported it,
  // and its observations stay in memory without a retry or a warning each time.
  if (typo_store_->save_blocked()) return false;
  if (!typo_learning_cache_.Save(*typo_store_, typo_last_observation_epoch_sec_)) {
    if (runtime_logger_) {
      runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "typo_store_save_failed", {});
    }
    return false;
  }
  typo_unsaved_observations_ = 0;
  last_successful_typo_save_steady_ = std::chrono::steady_clock::now();
  return true;
}

bool InferenceEngine::FlushTypoStore() {
  bool ok = true;
  bool pending = false;
  {
    std::lock_guard<std::mutex> typo_lock(typo_store_mutex_);
    ok = SaveTypoStoreLocked();
    pending = TypoSavePendingLocked();
  }
  // Like the learning store, a failed save is retried after another interval.
  if (pending) ScheduleTypoFlush();
  return ok;
}

bool InferenceEngine::TypoSavePendingLocked() const {
  return !typo_deletion_writing_ && typo_store_ && typo_unsaved_observations_ > 0 &&
         !typo_store_->save_blocked();
}

void InferenceEngine::ScheduleTypoFlush() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  // An earlier schedule stands, so the interval counts from the first unsaved
  // observation. With interval 0 every observation saves at once, and a failed
  // save waits for the next observation, as in the learning store.
  if (typo_flush_due_steady_.has_value() || config_.learning_flush_interval_sec == 0) return;
  typo_flush_due_steady_ =
      std::chrono::steady_clock::now() + std::chrono::seconds(config_.learning_flush_interval_sec);
  learning_flush_cv_.notify_all();
}

void InferenceEngine::NoteLearningMutationLocked(uint64_t now_epoch_sec,
                                                 PendingLearningSave& save) {
  if (!store_) {
    return;
  }

  const bool starts_new_burst = unsaved_observations_ == 0;
  const auto mutation_steady = std::chrono::steady_clock::now();
  const bool burst_start_flush_due =
      starts_new_burst && (!last_successful_learning_save_steady_.has_value() ||
                           mutation_steady - *last_successful_learning_save_steady_ >=
                               std::chrono::seconds(config_.learning_flush_interval_sec));

  ++unsaved_observations_;
  if (!first_unsaved_observation_epoch_sec_.has_value()) {
    first_unsaved_observation_epoch_sec_ = now_epoch_sec;
    first_unsaved_observation_steady_ = mutation_steady;
  }
  last_unsaved_observation_epoch_sec_ = now_epoch_sec;
  learning_flush_cv_.notify_all();

  const bool flush_due = ShouldFlushLearningStoreLocked(now_epoch_sec);
  if (!LearningSaveBlockedLocked()) {
    if (burst_start_flush_due || flush_due) (void)BeginLearningSaveLocked(save);
  } else if (flush_due || (burst_start_flush_due && !learning_save_running_)) {
    // An observation that comes during a save continues that burst, so by itself it waits for
    // the interval.
    learning_save_requested_ = true;
  }
}

bool InferenceEngine::ShouldFlushLearningStoreLocked(uint64_t now_epoch_sec) const {
  if (!store_ || !store_->dirty() || unsaved_observations_ == 0) {
    return false;
  }
  if (config_.learning_flush_every_n > 0 &&
      unsaved_observations_ >= config_.learning_flush_every_n) {
    return true;
  }
  if (config_.learning_flush_interval_sec == 0) {
    return true;
  }
  return first_unsaved_observation_epoch_sec_.has_value() &&
         now_epoch_sec >= *first_unsaved_observation_epoch_sec_ &&
         now_epoch_sec - *first_unsaved_observation_epoch_sec_ >=
             config_.learning_flush_interval_sec;
}

bool InferenceEngine::LearningSaveBlockedLocked() const {
  return learning_erasure_in_progress_ || learning_save_running_ || learning_save_bars_ > 0 ||
         learning_saves_held_;
}

void InferenceEngine::ClearUnsavedObservationsLocked() {
  unsaved_observations_ = 0;
  first_unsaved_observation_epoch_sec_.reset();
  last_unsaved_observation_epoch_sec_.reset();
  first_unsaved_observation_steady_.reset();
  learning_save_requested_ = false;
}

bool InferenceEngine::BeginLearningSaveLocked(PendingLearningSave& save) {
  if (!store_) return false;
  if (!store_->dirty()) {
    ClearUnsavedObservationsLocked();
    return false;
  }
  if (learning_saves_held_) {
    learning_save_requested_ = true;
    return false;
  }
  save.timings_.Follow(&learning_save_progress_);
  if (last_unsaved_observation_epoch_sec_.has_value() ||
      first_unsaved_observation_epoch_sec_.has_value()) {
    save.timings_.Begin(learning::SaveStage::Prune);
    const uint64_t prune_epoch_sec = last_unsaved_observation_epoch_sec_.value_or(
        first_unsaved_observation_epoch_sec_.value_or(0));
    store_->Prune(config_.learning_max_records, config_.learning_min_weight, prune_epoch_sec);
  }
  save.timings_.Begin(learning::SaveStage::Copy);
  save.before_write_for_tests_ = before_learning_save_for_tests_;
  save.copy_.emplace(*store_);
  save.timings_.End();

  // Nothing below throws: from here the save runs until CompleteLearningSave ends it.
  store_->BeginSaveOfCopy();
  save.observations_ = unsaved_observations_;
  save.first_epoch_sec_ = first_unsaved_observation_epoch_sec_;
  save.last_epoch_sec_ = last_unsaved_observation_epoch_sec_;
  ClearUnsavedObservationsLocked();
  save.engine_ = this;
  learning_save_running_ = true;
  return true;
}

bool InferenceEngine::CompleteLearningSave(PendingLearningSave& save,
                                           std::chrono::milliseconds retry_budget) {
  if (!save.engine_) return true;
  bool saved = false;
  try {
    save.timings_.Begin(learning::SaveStage::Prepare);
    if (save.before_write_for_tests_) save.before_write_for_tests_(retry_budget);
    saved = save.copy_->Save(retry_budget, &save.timings_);
  } catch (...) {
    // A failed save like any other: reported below, and tried again.
    saved = false;
  }
  save.timings_.End();
  // Freed here, since the flush worker takes state_mutex_ again before `save` goes.
  save.copy_.reset();
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    store_->EndSaveOfCopy(saved);
    const auto now = std::chrono::steady_clock::now();
    if (saved) {
      last_successful_learning_save_steady_ = now;
    } else {
      // The observations of the copy are unsaved again, with those that came meanwhile.
      RecordLearningSaveFailureLocked();
      unsaved_observations_ += save.observations_;
      if (save.first_epoch_sec_) first_unsaved_observation_epoch_sec_ = save.first_epoch_sec_;
      if (!last_unsaved_observation_epoch_sec_)
        last_unsaved_observation_epoch_sec_ = save.last_epoch_sec_;
      first_unsaved_observation_steady_ = now;
    }
    save.engine_ = nullptr;
    learning_save_running_ = false;
  }
  learning_save_cv_.notify_all();
  learning_flush_cv_.notify_all();
  LogSlowLearningSave(save.timings_, saved);
  return saved;
}

InferenceEngine::PendingLearningSave::~PendingLearningSave() {
  // First, since the erasures that hold the turns of the other two wait for this one.
  if (engine_) (void)engine_->CompleteLearningSave(*this, std::chrono::milliseconds::zero());
  if (english_) (void)noted_by_->SaveEnglishStore(std::chrono::milliseconds::zero());
  if (auto_words_ && noted_by_->SaveAutoWords(*auto_words_) && promoted_) {
    try {
      noted_by_->RegisterConfirmedEnglishWord(*promoted_, "mining", english_epoch_);
    } catch (...) {
      // The word stays Confirmed, and the backfill of the next start registers it.
    }
  }
}

void InferenceEngine::NoteEnglishChange(PendingLearningSave& save) {
  save.noted_by_ = this;
  save.english_ = true;
}

void InferenceEngine::NoteAutoWordChange(PendingLearningSave& save,
                                         learning::AutoWordStore& store) {
  save.noted_by_ = this;
  save.auto_words_ = &store;
}

bool InferenceEngine::SaveLearningStore(std::chrono::milliseconds retry_budget) {
  PendingLearningSave save;
  {
    const auto lock = LockWithoutLearningSave();
    if (learning_erasure_in_progress_) return false;
    (void)BeginLearningSaveLocked(save);
  }
  return CompleteLearningSave(save, retry_budget);
}

std::unique_lock<std::mutex> InferenceEngine::LockHistoryWithoutLearningSave() {
  bool barred = false;
  while (true) {
    std::unique_lock history_lock(learning_history_mutex_);
    std::unique_lock state_lock(state_mutex_);
    if (!learning_save_running_) {
      if (barred) LiftLearningSaveBarLocked();
      return history_lock;
    }
    if (!barred) ++learning_save_bars_;
    barred = true;
    history_lock.unlock();
    learning_save_cv_.wait(state_lock, [this] { return !learning_save_running_; });
  }
}

void InferenceEngine::LiftLearningSaveBarLocked() {
  if (--learning_save_bars_ == 0) learning_flush_cv_.notify_all();
}

void InferenceEngine::LogSlowLearningSave(const learning::SaveStageTimings& timings,
                                          bool saved) const {
  if (!runtime_logger_ || timings.total() < slow_learning_save_threshold_) return;
  const auto to_ms = [](learning::SaveStageTimings::Clock::duration value) {
    return std::chrono::duration<double, std::milli>(value).count();
  };
  const auto stage_ms = [&](learning::SaveStage stage) { return to_ms(timings.elapsed(stage)); };
  using enum learning::SaveStage;
  runtime_logger_->Log(logging::RuntimeLogLevel::Warn, "learning_save_slow",
                       {{"result", logging::RuntimeLogSafeText(saved ? "ok" : "error")},
                        {"latency_ms", to_ms(timings.total())},
                        {"prune_ms", stage_ms(Prune)},
                        {"copy_ms", stage_ms(Copy)},
                        {"prepare_ms", stage_ms(Prepare)},
                        {"serialize_ms", stage_ms(Serialize)},
                        {"lock_wait_ms", stage_ms(LockWait)},
                        {"verify_ms", stage_ms(Verify)},
                        {"encrypt_ms", stage_ms(Encrypt)},
                        {"write_ms", stage_ms(Write)},
                        {"flush_ms", stage_ms(Flush)},
                        {"replace_ms", stage_ms(Replace)},
                        {"cleanup_ms", stage_ms(Cleanup)}});
}

void InferenceEngine::LogStalledLearningSave() {
  if (!runtime_logger_ || !runtime_logger_->enabled()) return;
  const auto stall = learning_save_progress_.TakeStall(stalled_learning_save_threshold_);
  if (!stall) return;
  runtime_logger_->Log(
      logging::RuntimeLogLevel::Warn, "learning_save_stalled",
      {{"stage", logging::RuntimeLogSafeText(std::string(learning::SaveStageName(stall->stage)))},
       {"latency_ms", std::chrono::duration<double, std::milli>(stall->elapsed).count()}});
}

void InferenceEngine::RecordLearningSaveFailureLocked() {
  last_error_ = kLearningSaveError;
  std::cerr << "error: " << kLearningSaveError << std::endl;
}

void InferenceEngine::RecordUserDictionaryFailureLocked(const char* error) {
  last_error_ = error;
  std::cerr << "error: " << error << std::endl;
}

void InferenceEngine::LearningFlushWorker() {
  constexpr auto no_deadline = (std::chrono::steady_clock::time_point::max)();
  std::unique_lock<std::mutex> lock(state_mutex_);
  const auto exposure_expiry = [this]() -> std::optional<std::chrono::steady_clock::time_point> {
    if (exposures_.empty() || exposure_clock_for_tests_) return std::nullopt;
    return exposures_.front().expires;
  };
  while (!learning_flush_stop_) {
    const auto now = std::chrono::steady_clock::now();
    if (!exposure_clock_for_tests_) PruneExpiredExposuresLocked(now);
    PruneExpiredTypoWordsLocked(now);
    // learning-data-management-spec §15: the persona is computed at startup (the store
    // is loaded before the engine) and again every kPersonaRefreshInterval.
    const auto persona_due =
        store_
            ? (persona_computed_steady_ ? *persona_computed_steady_ + kPersonaRefreshInterval : now)
            : no_deadline;
    if (store_ && now >= persona_due) {
      RefreshPersonaLocked();
      continue;
    }

    // The typo store saves under typo_store_mutex_ alone, so the worker lets
    // go of state_mutex_ for it (the two are never held in that order).
    if (typo_flush_due_steady_.has_value() &&
        std::chrono::steady_clock::now() >= *typo_flush_due_steady_) {
      typo_flush_due_steady_.reset();
      lock.unlock();
      (void)FlushTypoStore();
      lock.lock();
      continue;
    }
    const auto learning_due = LearningFlushDueLocked();
    if (learning_due && std::chrono::steady_clock::now() >= *learning_due) {
      PendingLearningSave save;
      (void)BeginLearningSaveLocked(save);
      lock.unlock();
      (void)CompleteLearningSave(save, std::chrono::milliseconds::zero());
      lock.lock();
      continue;
    }

    const auto typo_due = typo_flush_due_steady_;
    const auto exposure_due = exposure_expiry();
    const auto typo_words_due = TypoWordsExpiryLocked();
    const auto wake_due =
        (std::min)({persona_due, learning_due.value_or(no_deadline), typo_due.value_or(no_deadline),
                    exposure_due.value_or(no_deadline), typo_words_due.value_or(no_deadline)});
    const auto schedule_changed = [&] {
      return learning_flush_stop_ || LearningFlushDueLocked() != learning_due ||
             typo_flush_due_steady_ != typo_due || exposure_expiry() != exposure_due ||
             TypoWordsExpiryLocked() != typo_words_due;
    };
    if (wake_due == no_deadline) {
      learning_flush_cv_.wait(lock, schedule_changed);
    } else {
      learning_flush_cv_.wait_until(lock, wake_due, schedule_changed);
    }
  }
}

std::optional<std::chrono::steady_clock::time_point> InferenceEngine::LearningFlushDueLocked()
    const {
  if (LearningSaveBlockedLocked() || !store_ || !store_->dirty()) return std::nullopt;
  if (learning_save_requested_) return (std::chrono::steady_clock::time_point::min)();
  if (config_.learning_flush_interval_sec == 0 || !first_unsaved_observation_steady_) {
    return std::nullopt;
  }
  return *first_unsaved_observation_steady_ +
         std::chrono::seconds(config_.learning_flush_interval_sec);
}
}  // namespace azookey::host
