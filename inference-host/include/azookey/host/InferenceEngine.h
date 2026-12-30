#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "azookey/core/AppProfileResolver.h"
#include "azookey/core/EtwLogger.h"
#include "azookey/core/IConverter.h"
#include "azookey/host/AiBackend.h"
#include "azookey/host/CandidateTags.h"
#include "azookey/host/DictionaryCandidateProvider.h"
#include "azookey/host/EnglishCandidates.h"
#include "azookey/host/EnglishDictionaryStore.h"
#include "azookey/host/HealthStateMachine.h"
#include "azookey/host/LearningDataManager.h"
#include "azookey/host/NllScorer.h"
#include "azookey/host/RewriterData.h"
#include "azookey/host/TypoCorrectionPolicy.h"
#include "azookey/host/UserLearningScorer.h"
#include "azookey/host/ZenzaiDecodeStats.h"
#include "azookey/host/ZenzaiPromptFormat.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/DictionaryStore.h"
#include "azookey/learning/FileLock.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/Persona.h"
#include "azookey/learning/Reranker.h"
#include "azookey/learning/RerankerTraceStore.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/UserDictionary.h"
#include "azookey/learning/UserDictionaryTextImport.h"
#include "azookey/logging/RuntimeLogger.h"
#include "azookey/reranker/TinyRerankerRuntime.h"

namespace azookey::host {

class Dispatcher;

// Removes candidates whose surface holds a Private Use Area character (U+E000..U+F8FF), the
// last filter before a candidate list is returned. The rest keep their order.
void DropPrivateUseCandidates(std::vector<core::Candidate>& candidates);

// For a `reading` that still holds ASCII letters, removes the model candidates whose surface
// mixes kana with ASCII letters (`あっpエ`). Surfaces with only one of the two, kanji with letters,
// and candidates from any other source stay. Applies whether or not English candidates are on.
// english_ranges are the byte ranges of `reading` that M63 English segments occupy
// (docs/mixed-english-auto-conversion-spec.md section 7): their letters do not count, and the
// surface is judged without the first occurrence, in order, of each segment's text.
void DropMixedKanaAsciiModelCandidates(
    std::vector<core::Candidate>& candidates, const std::string& reading,
    const std::vector<std::pair<size_t, size_t>>& english_ranges = {});

// Removes the model candidates whose surface repeats one unit (1 to 4 characters) three times or
// more in a row where `reading` has no such repeat (`New!!!!!!`, `病院🏥🏥🏥`, `製品保証・・・・`,
// `明日明日明日` for あした). Kana are compared with hiragana and katakana folded together. Other
// sources and the order of the rest stay.
void DropRepeatedUnitModelCandidates(std::vector<core::Candidate>& candidates,
                                     const std::string& reading);

// M63-B (docs/mixed-english-auto-conversion-spec.md sections 7, 10 and 12): how a
// reading that holds M63 English segments is converted.
struct MixedConversionOptions {
  bool capture_exposure_features{};
  bool capture_typo_words{};
  // Byte ranges of the reading that the English segments occupy (section 7).
  std::vector<std::pair<size_t, size_t>> english_ranges;
  // Section 10: the conversion ends by the earlier of this and the Zenzai budget.
  std::optional<std::chrono::steady_clock::time_point> deadline;
  // Section 12: false converts the reading as given, without typo correction (M35 / M55). A
  // secure request sets it false (typo-correction-learning-spec section 12.12.2).
  bool typo_correction{true};
  // false skips the NLL rerank (the section 8.3 extra conversions).
  bool nll{true};
  // M66 (segment-editing-spec section 5.3): the reading after a first segment's. Non-empty
  // makes the request a first segment's: the lattice searches it after the reading and gives
  // the first segment's surfaces; nothing else reads it. Set it with typo_correction false, so
  // the reading the first segment ends with is the one converted.
  std::string remaining_reading;
  // M55 (typo-correction-learning-spec section 12.13): the request's raw_keys, which rank and
  // aggressive make key-edit hypotheses from. Empty makes them from the reading alone.
  std::string raw_keys;
  // M55 (typo-correction-learning-spec section 12.7): false makes no reading hypothesis, while the
  // v1 pairs still apply. QueryAmbiguousCandidatesEx sets it false for the typed reading.
  bool typo_hypotheses{true};
  bool secure{};
  // Host privacy_mode_secure or a parent conversion's secure flag for NLL.
  bool nll_privacy_secure{};
  // M48 code profile keeps M55 hypothesis words in the labelled suggestion frame.
  bool typo_hypotheses_suggestions_only{};
  // docs/neural-reranker-nll-spec.md section B13: a QueryCandidates request whose hypothesis words
  // NLL may reorder, when EngineConfig::typo_hypothesis_nll is enabled. A QueryBatchConversion
  // chunk leaves it false and keeps the typo_score order.
  bool typo_hypothesis_nll{};
  // The request's process name, for the app bonus of typo-correction-learning-spec section 12.9.
  // It counts only while EngineConfig::typo_record_app_name is on, and never when `secure`.
  std::string app_name;
};

struct InferenceTelemetry {
  uint64_t request_id{};
  core::EtwGuid client{};
  std::string_view trace_id{};
};

enum class BackendKind {
  Cpu,
  Cuda,
  Vulkan,
};

constexpr const char* BackendName(BackendKind backend) {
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

// M53 dictionary.*; Base remains available independently of these switches.
struct DictionaryLayerConfig {
  bool sudachi_enabled{true};
  bool neologd_enabled{false};
  bool named_entity_enabled{true};
  bool technical_terms_enabled{true};
  bool user_dictionary_enabled{true};
  bool auto_words_enabled{true};
};

// Where stage 2 places the lattice's paths, always below the model's first candidate
// (docs/lattice-conversion-spec.md section 3.3): just below it (and below the path through a
// conjugated user dictionary word, user-dictionary-pos-spec section 5.3), or below the model's
// lowest candidate.
enum class LatticeModelBand { BelowModelBest, BelowModelLowest };

// M65 lattice conversion (docs/lattice-conversion-spec.md section 3). Internal switches, not
// settings.json keys.
struct LatticeConfig {
  // Stage 1 (section 3.2): the N-best on requests that do not go through the model. Off also
  // keeps LoadBundledDictionaryLayers from loading lattice_core (bench --lattice off).
  bool enabled{true};
  // Stage 2 (section 3.3, DEV-2102): on a request the model answered and NLL rerank scores, the
  // lattice's first `with_model_paths` paths join NLL's candidate set in `with_model_band`. Only
  // the ones NLL scored stay; when NLL does not apply, the candidates are as with stage 2 off.
  // Needs `enabled`. Off by default; bench --lattice-with-model switches it for measurement.
  bool with_model{false};
  size_t with_model_paths{4};
  LatticeModelBand with_model_band{LatticeModelBand::BelowModelBest};
};

// docs/typo-correction-learning-spec.md section 12.16 HYP_NLL_ENABLED, HYP_NLL_TOP_N and
// HYP_NLL_BUDGET_MS (docs/neural-reranker-nll-spec.md section B13), as measured by DEV-2308.
inline constexpr bool kHypNllEnabled = true;
inline constexpr uint32_t kHypNllTopN = 3;
inline constexpr int32_t kHypNllBudgetMs = 30;
// Section B13's two formulations: every word under the typed reading's prompt, which shares the
// conversion's prefix, or each word under its own hypothesis's reading.
enum class TypoHypothesisNllPrompt { TypedReading, HypothesisReading };
struct TypoHypothesisNllConfig {
  bool enabled{kHypNllEnabled};
  uint32_t top_n{kHypNllTopN};         // clamped to 1..16
  int32_t budget_ms{kHypNllBudgetMs};  // clamped to 5..60
  TypoHypothesisNllPrompt prompt{TypoHypothesisNllPrompt::TypedReading};
};

// azookey_bench only (section B13): what the ordering did on a request. The readings stay in the
// process; nothing logs them.
struct TypoHypothesisNllObservation {
  // As the typo_hyp_nll log event's, or "disabled" when the ordering was off for the request.
  std::string reason;
  double latency_ms{};
  struct Word {
    std::string reading;
    bool shown{};     // its surface is a candidate of the conversion already
    bool lead{};      // the aggressive lead
    bool eligible{};  // TypoHypothesisNllPlan::eligible
    bool target{};
  };
  // The hypothesis words in typo_score order.
  std::vector<Word> words;
  // Indices of `words`: the targets in the order NLL put them, empty unless reason is applied.
  std::vector<size_t> reordered;
};

// M25 power-saving lanes (docs/copilot-pc-backend-spec.md section 6.2). Fast: one Zenzai pass with
// a single beam. Heavy: the full beam and the extra passes on top of it (the NLL rerank).
enum class InferenceLane { Fast, Heavy };

struct EngineConfig {
  DictionaryLayerConfig dictionary;
  RewriterConfig rewriters;
  // M48 profilesByApp, published with the rest of the config so a query reads
  // one consistent snapshot without taking the UpdateConfig lock. Null means
  // no profiles: every app gets the global settings.
  std::shared_ptr<const core::AppProfileResolver> app_profiles;
  // M60 inline English candidates (settings inlineEnglish*).
  EnglishCandidateConfig english;
  NllConfig nll;
  reranker::TinyRerankerConfig tiny_reranker;
  bool exposure_trace_enabled{};
  LatticeConfig lattice;
  BackendKind backend{BackendKind::Cpu};
  std::string model_path;
  std::optional<int32_t> n_gpu_layers;
  std::optional<int32_t> inference_threads;
  // Resolved by ApplyRuntimeSettingsToEngineConfig from the power source and powerProfile.
  InferenceLane inference_lane{InferenceLane::Heavy};
  uint32_t max_candidates{9};
  uint32_t max_context_length{30};
  bool enable_live_conversion{true};
  bool dynamic_punctuation{false};
  double segment_boundary_confidence{0.5};
  std::string punctuation_rules_path{"%LOCALAPPDATA%\\azooKey\\punctuation-rules.tsv"};
  double learning_alpha{0.8};
  // M54: rank with UserLearningScorer instead of the M7 reranker. Internal
  // switch, off until M52 calibrates the section 13 constants; not a
  // settings.json key.
  bool user_learning_scorer_enabled{false};
  size_t learning_flush_every_n{8};
  uint64_t learning_flush_interval_sec{5};
  size_t learning_max_records{10000};
  double learning_min_weight{0.05};
  // Internal prediction policy from user-learning-enhancement-spec.md section 14.6.
  // These values are runtime configuration, not persisted settings keys.
  size_t prediction_learning_max_entries{3};
  double prediction_learning_min_score{0.05};
  // Default score for user-dictionary entries that lack an explicit value.
  double user_word_default_score{1.5};
  // M35 / M55 typo correction; docs/typo-correction-learning-spec.md sections 5-2 and 12.6:
  // off, suggest, rank or aggressive, with the v1 auto_replace read as aggressive.
  std::string typo_correction_mode{"suggest"};
  uint32_t typo_min_count{learning::kTypoCorrectionDefaultMinCount};
  // M55 rank and aggressive: typoCorrection.maxReadingHypotheses, minConfidenceForRanking and
  // minConfidenceForTopCandidate (section 12.14).
  uint32_t typo_max_reading_hypotheses{3};
  double typo_min_confidence_for_ranking{0.70};
  double typo_min_confidence_for_top_candidate{0.90};
  // typoCorrection.recordAppName (section 12.12): a recorded typo event keeps
  // the normalized app name; false leaves it NULL. It also turns the app bonus
  // of section 12.9 on.
  bool typo_record_app_name{false};
  // Section 12.16: rank and aggressive make reading hypotheses only for a reading of at most
  // this many code points and raw_keys of at most this many keys. Not settings keys.
  uint32_t typo_hypothesis_max_reading{10};
  uint32_t typo_hypothesis_max_keys{20};
  // Section 12.16 HYP_NLL_* (docs/neural-reranker-nll-spec.md section B13): the hypothesis words'
  // NLL ordering. Internal values, not settings keys, and apart from nll.enabled.
  TypoHypothesisNllConfig typo_hypothesis_nll;
  // M36 mining and trending; docs/auto-word-registration-spec.md section 8.
  bool auto_word_mining_enabled{true};
  bool auto_word_trending_enabled{false};
  uint32_t auto_word_trending_interval_hours{24};
  bool auto_word_auto_register{false};
  uint32_t auto_word_min_count{3};
  // M32 update check; docs/sideload-packaging-spec.md section 6. Read by the Host's
  // UpdateChecker from the startup config and from on_config_applied; the engine itself does
  // not use them. auto_update_enabled is already false under privacy.mode=offline or secure.
  bool auto_update_enabled{false};
  std::string auto_update_channel{"stable"};
  uint32_t auto_update_check_interval_hours{24};
  // Score for a confirmed auto-word that carries none of its own (every mined
  // word). Below user_word_default_score so an explicit user entry for the same
  // surface wins the merge, and above a typical static-dictionary hit
  // (frequency + base priority 0.20 + exact bonus 0.10). Spec section 6.
  double auto_word_default_score{1.2};
};

struct ModelLoadOptions {
  std::string path;
  BackendKind backend{BackendKind::Cpu};
  std::optional<int32_t> n_gpu_layers;
  // Optional per-load override. Production callers pass the configured runtime value.
  std::optional<int32_t> n_threads;
  // Test-only fixture switch for no-llama builds; production callers leave this false.
  bool mock_zenzai_candidates_for_tests{false};
  // Format declared by the model catalog entry. Unset infers it from the GGUF vocabulary.
  std::optional<ZenzaiPromptFormat> prompt_format;
  // When prompt_format is unset, asked for it on the loading thread once the file passed the
  // probe (DEV-1821: the catalog match hashes the file, which must not hold up the caller).
  std::function<std::optional<ZenzaiPromptFormat>()> resolve_prompt_format;
  // Test-only hook used to prove loading work runs outside state_mutex_.
  std::function<void()> before_probe_for_tests;
  // Test-only fault injection at each backend load attempt.
  std::function<void(BackendKind)> before_load_for_tests;
};

struct ModelLoadResult {
  bool ok{false};
  std::optional<std::string> error;
};

// DEV-1572: a user dictionary edit waits at most this long, from the receipt of
// the request, for the other edits of this Host and for the cross-process file
// lock together. The CLI's response wait (kPersistentCommandResponseTimeoutMs)
// is this plus the save's retry budgets plus one second.
inline constexpr std::chrono::milliseconds kUserDictionaryEditWaitBudget =
    learning::kDefaultFileLockTimeout;

enum class UserDictionaryEditResult {
  Ok,
  // Remove of a word the dictionary does not hold; nothing was written.
  NotFound,
  // No user dictionary is attached.
  Unavailable,
  // The wait budget ran out before the edit could be saved; nothing was written.
  Busy,
  LockFailed,
  LoadFailed,
  SaveFailed,
  // The dictionary on disk has version 3 or later; nothing was written
  // (user-dictionary-pos-spec section 3.2).
  DictionaryTooNew,
  // A text import: the dictionary refuses to save after a failed load, or it
  // would hold more words than the limit (user-dictionary-pos-spec 6.7, 6.8).
  StoreUnavailable,
  TooManyWords,
};

constexpr const char* UserDictionaryEditResultName(UserDictionaryEditResult result) {
  switch (result) {
    case UserDictionaryEditResult::Ok:
      return "ok";
    case UserDictionaryEditResult::NotFound:
      return "not_found";
    case UserDictionaryEditResult::Unavailable:
      return "unavailable";
    case UserDictionaryEditResult::Busy:
      return "busy";
    case UserDictionaryEditResult::LockFailed:
      return "lock_failed";
    case UserDictionaryEditResult::LoadFailed:
      return "load_failed";
    case UserDictionaryEditResult::SaveFailed:
      return "save_failed";
    case UserDictionaryEditResult::DictionaryTooNew:
      return "dictionary_too_new";
    case UserDictionaryEditResult::StoreUnavailable:
      return "store_unavailable";
    case UserDictionaryEditResult::TooManyWords:
      return "too_many_words";
  }
  return "unavailable";
}

// Where the time of one edit went, for the Host's structured log. Durations
// are in milliseconds; a stage the edit did not reach stays 0.
struct UserDictionaryEditReport {
  UserDictionaryEditResult result{UserDictionaryEditResult::Unavailable};
  double writer_wait_ms{};
  double lock_wait_ms{};
  double load_ms{};
  double save_ms{};
  double total_ms{};
  bool load_skipped{false};
};

struct UserDictionaryEditOptions {
  // The wait budget is measured from here; the Dispatcher passes the receipt.
  std::chrono::steady_clock::time_point received{std::chrono::steady_clock::now()};
  std::chrono::milliseconds wait_budget{kUserDictionaryEditWaitBudget};
  UserDictionaryEditReport* report{nullptr};
};

struct EngineHealthSnapshot {
  BackendKind backend{BackendKind::Cpu};
  bool model_loaded{false};
  bool model_preload_in_progress{false};
  std::string model_path;
  std::optional<std::string> last_error;
  size_t learning_entries{};
  size_t user_dict_entries{};
  HealthState health_state{HealthState::Healthy};
  // The prompt format the loaded Zenzai model runs with; nullopt when no Zenzai model is loaded.
  std::optional<ZenzaiPromptFormat> prompt_format;
};

class InferenceEngine {
 public:
  // What a request still has to write once its locks are gone: a learning store save that has
  // started (the copy to write, with the unsaved counts it covers), and whether it changed the
  // English learning or the new words, which are copied only when their turn to be saved comes.
  // Destroying it writes them in that order, so declare it before the locks that must not be held
  // for the write.
  class PendingLearningSave {
   public:
    PendingLearningSave() = default;
    ~PendingLearningSave();
    PendingLearningSave(const PendingLearningSave&) = delete;
    PendingLearningSave& operator=(const PendingLearningSave&) = delete;

   private:
    friend class InferenceEngine;
    InferenceEngine* engine_{nullptr};  // Set from the start of the save to its end.
    std::optional<learning::LearningStore> copy_;
    learning::SaveStageTimings timings_;
    std::function<void(std::chrono::milliseconds)> before_write_for_tests_;
    size_t observations_{0};
    std::optional<uint64_t> first_epoch_sec_;
    std::optional<uint64_t> last_epoch_sec_;
    // Set by the two notes below, whether or not a save of the learning store started.
    InferenceEngine* noted_by_{nullptr};
    bool english_{false};
    learning::AutoWordStore* auto_words_{nullptr};
    // A word that the request promoted to Confirmed, for the English dictionary once it is saved,
    // and the registration epoch from before.
    std::optional<std::string> promoted_;
    uint64_t english_epoch_{0};
  };

  InferenceEngine(std::unique_ptr<core::IConverter> converter, learning::LearningStore* store,
                  EngineConfig config, logging::RuntimeLogger* runtime_logger = nullptr);
  ~InferenceEngine();

  // External, non-owning. May be nullptr (no user dictionary).
  void SetUserDictionary(learning::UserDictionary* dict);
  // External, non-owning; nullptr disables typo correction entirely (M35).
  // The store is the M55 v2 store (typo-correction-learning-spec section
  // 12.8), already loaded; the engine applies the writes suspension to it.
  void SetTypoStore(learning::TypoLearningStore* store);
  // Section 12.12.2: suspend new observations and pattern events while the
  // Host's secure setting is on. Pending data follows the regular flush schedule.
  // The caller passes the published privacy_mode_secure at startup and after
  // every settings reload, including one that failed (which publishes secure).
  void SetTypoWritesSuspended(bool suspended);
  void SetTinyRerankerPrivacyMode(bool secure);
  // The Host owns the trace store and keeps it alive through engine shutdown.
  void SetRerankerTraceStore(learning::RerankerTraceStore* store);
  void SetExposureTracePolicy(bool enabled, bool learning_allowed);
  learning::RerankerTraceStats ExposureTraceStats() const;
  std::optional<uint64_t> BeginExposureCapture(bool allowed, bool secure);
  void SetExposureClockForTests(std::function<std::chrono::steady_clock::time_point()> clock);
  void SetTinyRerankerModelDirectories(std::filesystem::path user_models,
                                       std::filesystem::path bundled_models);
  // For tests and benchmarks: starts the model load if the settings need one and waits for it with
  // the engine locked. Returns whether the reranker is ready. Requests never wait for the load.
  bool WaitForTinyRerankerLoad(std::chrono::milliseconds timeout);
  // External, non-owning; nullptr disables new-word mining entirely (M36-A).
  void SetAutoWordStore(learning::AutoWordStore* store);
  // M60: the English learning channel (UserDataPaths::english_learning_path).
  // nullptr disables English learning; candidates are still offered.
  void SetEnglishLearningStore(learning::LearningStore* store);
  // Until ReleaseLearningSaves, neither the two learning stores nor the new words are saved, not
  // even by the destructor (learning-data-management-spec section 11.1). For a Host that does not
  // know yet whether it will serve: another one may be saving to the same files. Called before the
  // first request.
  void HoldLearningSaves();
  // Saves the kana store soon if a save came due meanwhile. Later calls do nothing.
  void ReleaseLearningSaves();

  // M60: English candidates for raw_romaji under the current config,
  // dictionary (loaded on first use, reloaded when the file changes) and the
  // English learning channel.
  EnglishCandidates QueryEnglishCandidates(const std::string& raw_romaji, uint64_t now_epoch_sec);
  // M63 (docs/mixed-english-auto-conversion-spec.md section 6.1): the English
  // dictionary's surfaces for lower_key, most frequent first, under the
  // current config. Empty when inlineEnglishDictionary is off or the
  // dictionary is missing or unreadable. Never the learned surfaces.
  std::vector<EnglishDictionaryEntry> LookupEnglishDictionary(std::string_view lower_key);
  // M63-B: runs compute on one snapshot of the same dictionary (nullptr when
  // LookupEnglishDictionary would find nothing), so the mixed lattice does not
  // take the locks and stat the files for each substring. compute may run
  // again when the files change under it, so it must not have side effects
  // beyond its own result; it must not call back into the engine, and the
  // Zenzai conversion runs after it returns.
  void WithEnglishDictionary(const std::function<void(const EnglishDictionary*)>& compute);
  // Records a committed English candidate under its lowercased raw romaji in
  // the English channel only. false for a duplicate observation_id or when no
  // English store is set.
  bool CommitEnglishObservation(const std::string& raw_romaji, const std::string& surface,
                                uint64_t now_epoch_sec, const std::string& observation_id = {},
                                const Dispatcher* connection = nullptr,
                                PendingLearningSave* save = nullptr);
  // M63-B (mixed-english-auto-conversion-spec sections 8.1 and 11): whether the
  // English channel holds a negative observation of lower_key. Never waits:
  // while the channel is locked, it answers as the last lookup or record of
  // the key did.
  bool IsEnglishSuppressed(std::string_view lower_key);
  // Section 11, for a commit that is not English: records a negative
  // observation of each candidate of `shown` that has segments, the English
  // tag and a raw romaji reading without capitals that section 8.1 (ii) makes
  // sure, unless chosen_surface is that word. The caller has checked that
  // learning is allowed. Call it without holding any engine mutex. Returns the
  // number of keys recorded.
  size_t RecordRejectedEnglish(const std::vector<ipc::CandidateField>& shown,
                               const std::string& chosen_surface, uint64_t now_epoch_sec,
                               PendingLearningSave* save = nullptr);
  // Test-only: runs while_held with the English channel lock held.
  // while_held must not take that lock on this thread.
  void HoldEnglishLockForTests(const std::function<void()>& while_held);
  // DEV-1584 (inline-english-candidate-spec section 4.8): an M36 word that has
  // just become Confirmed enters the English dictionary when inlineEnglishDictionary
  // is on and the surface is ASCII letters only, at least inlineEnglishMinLength
  // long, and not already there. source names the path in the log
  // ("new_word_resolve", "mining", "trending" or "backfill"). It takes
  // state_mutex_ briefly, and the upsert may wait for the dictionary's writer
  // lock; call it without holding any engine mutex.
  // epoch, when set, is EnglishRegistrationEpoch() read before the word's
  // Confirmed state was saved: a reset of the AutoWord store since then
  // cancels the upsert (DEV-1600). true when an upsert was attempted.
  bool RegisterConfirmedEnglishWord(const std::string& surface, std::string_view source,
                                    std::optional<uint64_t> epoch = std::nullopt);
  uint64_t EnglishRegistrationEpoch() const { return english_registration_epoch_.load(); }
  // DEV-1596 (section 4.8): an M36 word that has just left Confirmed for
  // Rejected leaves the English dictionary when a runtime upsert added it
  // (EnglishDictionaryStore::Retract). source names the path in the log
  // ("new_word_resolve", "forget" or "backfill"). Nothing is taken back while
  // another reading of surface is Confirmed. Call it without holding any
  // engine mutex. true when a retract was attempted (not NotAdded).
  bool RetractRejectedEnglishWord(const std::string& surface, std::string_view source);
  // DEV-1597 (section 4.8): registers the Confirmed AutoWord words the English
  // dictionary lacks, such as those confirmed before the wiring or by
  // `newwords confirm --offline`, then retracts the Rejected words whose
  // upsert the journal still holds (a retract that failed midway, DEV-1596).
  // Stops when stop() turns true, or after max_writes upserts and retracts.
  // Returns the number attempted. Meant for a background thread at startup.
  static constexpr size_t kMaxEnglishBackfillWrites = 256;
  size_t BackfillConfirmedEnglishWords(const std::function<bool()>& stop,
                                       size_t max_writes = kMaxEnglishBackfillWrites);
  struct DictionaryLoadResult {
    std::string name;
    bool loaded;
    std::string error;
  };
  // The static layers, then, while EngineConfig::lattice.enabled, lattice_core.azdic
  // (docs/lattice-conversion-spec.md section 8.2) as the last result.
  std::vector<DictionaryLoadResult> LoadBundledDictionaryLayers(
      const std::filesystem::path& directory);
  bool LoadDictionaryLayer(learning::LayerId layer, const std::filesystem::path& path,
                           bool verify = false);
  void EnableDictionaryLayer(learning::LayerId layer, bool enabled);
  // false on any failure, including a Busy wait budget (DEV-1572); the
  // dictionary on disk and in memory is then unchanged by this call.
  bool AddUserWord(const learning::UserWord& word, const UserDictionaryEditOptions& options = {});
  bool RemoveUserWord(const std::string& word, const std::string& ruby,
                      const UserDictionaryEditOptions& options = {});
  // user-dictionary-pos-spec section 6.8, steps 4 to 7: merges parsed words of
  // another IME's dictionary as AddUserWord edits. Pass the end of the parse as
  // options.received. False on any failure (report->result names it); the
  // dictionary on disk and in memory is then unchanged.
  bool ImportUserDictionaryText(const std::vector<learning::UserWord>& words,
                                learning::ImportConflictPolicy policy,
                                const UserDictionaryEditOptions& options,
                                learning::TextImportMergeCounts* counts);
  // Section 6.8, step 3: what that import would do to the dictionary served
  // now, from a copy of its keys. Ok, Unavailable, DictionaryTooNew,
  // StoreUnavailable or TooManyWords; changes nothing.
  UserDictionaryEditResult DryRunUserDictionaryText(const std::vector<learning::UserWord>& words,
                                                    learning::ImportConflictPolicy policy,
                                                    learning::TextImportMergeCounts* counts);
  // Test-only (DEV-1740): the bundled TSV and the configured path that counts
  // as the default, in place of <exe>\data\english-words.tsv and
  // kDefaultEnglishDictionaryPath. Set it before the first lookup.
  void SetBundledEnglishDictionaryForTests(std::filesystem::path bundled_tsv,
                                           std::string default_path);
  // Test-only: runs when an edit or an import holds user_dict_writer_mutex_
  // and is about to wait for the user dictionary file lock. Set it before
  // any edit starts.
  void SetBeforeUserDictionaryFileLockForTests(std::function<void()> hook);
  // Test-only: the dictionary size limit of a text import in place of
  // learning::kTextImportMaxWords (user-dictionary-pos-spec section 6.7).
  void SetUserDictionaryTextImportWordLimitForTests(size_t limit) {
    user_dict_import_word_limit_ = limit;
  }
  // Test-only: runs without any engine lock just before each learning store save,
  // with the transient-conflict retry budget that save is given. Set it before
  // any observation is committed. One that throws fails the save.
  void SetBeforeLearningSaveForTests(std::function<void(std::chrono::milliseconds)> hook);
  // Test-only: the time from which a learning store save is logged as slow, in place of
  // 200 ms (learning-data-management-spec section 11.1). Set it before any observation is
  // committed.
  void SetSlowLearningSaveThresholdForTests(std::chrono::milliseconds threshold) {
    slow_learning_save_threshold_ = threshold;
  }
  // Logs learning_save_stalled with the stage a learning store save is in, when its part under
  // state_mutex_ or its part without has been running for a second, once for each. Takes no
  // engine lock, so a request may call it before it waits for that save.
  void LogStalledLearningSave();
  // Test-only: that second. Set it from the thread that calls LogStalledLearningSave.
  void SetStalledLearningSaveThresholdForTests(std::chrono::milliseconds threshold) {
    stalled_learning_save_threshold_ = threshold;
  }
  // Test-only: the budget of a lattice built after the model fell back (15 ms,
  // docs/lattice-conversion-spec.md section 3.2), so a slow build (coverage) does not cut the
  // lattice off by time. Set it before any query.
  void SetLatticeFallbackBudgetForTests(std::chrono::nanoseconds budget);
  // azookey_bench only (conversion-quality-benchmark-spec section 15.5): the instruction_profile
  // of the contexts QueryCandidates gives the model conversion and NLL rerank. The Host never
  // calls it, so its requests keep the empty profile (zenzai-inference-spec section 9.4.2).
  void SetBenchInstructionProfile(std::string profile);
  // azookey_bench only (DEV-2102): closes the NLL breaker (neural-reranker-nll-spec section B8) as
  // a settings change does, so a run measures each request's NLL apart from the earlier requests.
  void ResetNllBreakerForBench();
  // Test-only: receives the context QueryCandidates gives NLL rerank, whenever NLL is enabled and
  // the request is not live, before the model check. Set it before any query.
  void SetNllContextObserverForTests(std::function<void(const core::ConversionContext&)> hook);
  using NllRerankForTests = std::function<NllOutcome(std::vector<core::Candidate>&)>;
  // Test-only: takes the place of the model's NLL rerank (ZenzaiModelConverter::RerankNll) on a
  // request it would score, with the merged candidates. Set it before any query.
  void SetNllRerankForTests(NllRerankForTests hook);
  // azookey_bench only (neural-reranker-nll-spec section B13): called on every request that made
  // hypothesis words for rank or aggressive, whether the NLL ordering was on or not. It must not
  // call back into the engine. Set it before any query.
  void SetTypoHypothesisNllObserverForBench(
      std::function<void(const TypoHypothesisNllObservation&)> observer);
  using TypoHypothesisNllForTests =
      std::function<NllEvaluation(const std::string& reading, std::span<const std::string> surfaces,
                                  const core::ConversionContext& context)>;
  // Test-only: takes the place of the model's scoring of the hypothesis words (section B13), and
  // of the check that the model converted the request. Set it before any query.
  void SetTypoHypothesisNllForTests(TypoHypothesisNllForTests hook);
  using TinyRerankerFeatureObserverForTests =
      std::function<void(std::span<const core::Candidate>, std::span<const std::array<float, 12>>)>;
  // Test-only: runs under state_mutex_ just before applying the learned ranking. The views are
  // valid only during the callback, which must not call back into the engine.
  void SetTinyRerankerFeatureObserverForTests(TinyRerankerFeatureObserverForTests hook);
  void SetTinyRerankerRuntimeFactoryForTests(
      reranker::TinyRerankerRuntime::Factory factory,
      std::optional<std::chrono::milliseconds> watchdog_timeout = {});

  bool LoadModel();
  AiTransformResult TransformLocal(const AiTransformRequest& request,
                                   const std::atomic<bool>* cancel, AiDeadline deadline);
  bool LoadModel(const ModelLoadOptions& options);
  ModelLoadResult LoadModelWithResult();
  ModelLoadResult LoadModelWithResult(const ModelLoadOptions& options);
  bool StartModelPreload(ModelLoadOptions options);
  void WaitForModelPreload();

  struct ExposureFeature {
    std::string surface;
    std::string reading;
    core::CandidateSource source;
    std::array<float, 12> values;
    bool Matches(const core::Candidate& candidate) const;
  };

  struct CandidatesResult {
    std::vector<core::Candidate> candidates;
    // Non-empty only under typo_correction_mode aggressive (the v1 auto_replace): the
    // reading the conversion actually ran on, so the TIP can replace its preedit.
    std::string corrected_reading;
    // The Zenzai conversion stopped at its deadline (the budget or
    // MixedConversionOptions::deadline): its candidates are best-so-far or the
    // fallback's (M63-B section 10 leaves such a conversion out).
    bool model_deadline_exceeded{false};
    // The model converter answered the reading with its fallback's candidates (benchmark spec
    // section 6.3), whether or not a marked one is still shown.
    bool model_fell_back{false};
    // The Zenzai decode statistics of the conversion of the reading itself, taken before a later
    // conversion of the same request (the typo-correction-learning-spec section 12.16
    // reconversion, the M35 suggestion) replaces the converter's last ones. nullopt without the
    // model converter or when the converter kept none.
    std::optional<ZenzaiDecodeStats> model_decode_stats;
    std::vector<ExposureFeature> exposure_features;
    struct TypoWord {
      std::string surface;
      std::string reading;
      core::CandidateSource source{};
      std::string observed_pattern;
      std::string intended_pattern;
      std::string typo_type;
      bool first{};
    };
    std::vector<TypoWord> typo_words;
  };

  // The Dispatcher supplies the final response's words. The token invalidates
  // captures started before a privacy transition, disconnect or erasure.
  std::optional<uint64_t> BeginTypoCapture(const Dispatcher* connection);
  void PublishTypoWords(const Dispatcher* connection, uint64_t generation,
                        const std::string& reading, std::vector<CandidatesResult::TypoWord> words);
  void ClearTypoConnection(const Dispatcher* connection);
  void ClearTypoLearning();
  void NoteUnlearnedTypoCommit(const Dispatcher* connection, const std::string& observation_id);

  std::optional<std::string> PublishExposure(
      uint64_t generation, std::string_view client_id, std::string_view context,
      const std::vector<ipc::CandidateField>& candidates,
      std::vector<std::optional<std::array<float, 12>>> features);

  // QueryCandidates with optional cancel polling, plus the typo-corrected
  // reading (M35). Returns an empty result when *cancel is observed true.
  // cancel may be nullptr.
  CandidatesResult QueryCandidatesEx(const std::string& kana, const std::string& context,
                                     uint64_t now_epoch_sec, const std::atomic<bool>* cancel,
                                     uint32_t max_candidates = 0, bool live = false,
                                     const InferenceTelemetry* telemetry = nullptr,
                                     const TagBoosts* tag_boosts = nullptr,
                                     const MixedConversionOptions* mixed = nullptr);

  // M14: one best candidate from the live path (live = true): a loaded model
  // decodes one beam and skips NLL and the typo suggestion; without a model the
  // fallback converter answers. Keeps dictionary and learning ranking.
  std::optional<core::Candidate> QueryLiveConversion(const std::string& kana,
                                                     const std::string& context,
                                                     uint64_t now_epoch_sec,
                                                     const std::atomic<bool>* cancel,
                                                     const InferenceTelemetry* telemetry = nullptr,
                                                     const MixedConversionOptions* mixed = nullptr);

  // Candidates only; equivalent to QueryCandidatesEx(...).candidates.
  std::vector<core::Candidate> QueryCandidates(const std::string& kana, const std::string& context,
                                               uint64_t now_epoch_sec,
                                               const std::atomic<bool>* cancel,
                                               uint32_t max_candidates = 0, bool live = false,
                                               const InferenceTelemetry* telemetry = nullptr);

  // Backwards-compatible overload without cancel support.
  std::vector<core::Candidate> QueryCandidates(const std::string& kana, const std::string& context,
                                               uint64_t now_epoch_sec);

  // DEV-1734 (legacy-parity-spec section 5.4): the candidate window
  // (QueryCandidatesEx with live = false) of `kana` when `alternatives` are other
  // readings of the same romaji, from the TIP. Only the first usable alternative
  // (non-empty, not longer than kana) is converted too, and only when M35 left
  // kana as typed and its conversion did not run out of time.
  // - DEV-1773: when the learning store has a commit of a shown candidate under
  //   either reading, the reading with the higher best decayed weight
  //   (LearningStore::Score) wins and a tie keeps kana. Winning, the alternative
  //   switches as below with comparable model scores; otherwise its learned
  //   candidates move to the front of kana's, keeping their own reading, with
  //   no corrected_reading. The model scores are compared only when neither
  //   reading has such a commit.
  // - With model candidates for both readings, the alternative's result comes
  //   back, with corrected_reading set to it, when its best model score beats
  //   kana's by more than kAmbiguousReadingModelMargin, followed by kana's first
  //   kAmbiguousReadingTypedKept candidates whose surfaces it lacks; otherwise
  //   kana's.
  // - Otherwise (no model, or a reading the model fell back on) kana's
  //   candidates come back, followed by the alternative's dictionary candidates
  //   whose surfaces kana's lack. These are the words of its dictionaries
  //   (DEV-2101), and when neither reading is a word as a whole, its first
  //   kAmbiguousReadingLatticePaths lattice paths (DEV-2366: naibugenninn gets
  //   内部原因), which stage 1 gives it with no model or once the model fell back.
  // `mixed` (M55 raw_keys) applies to kana's conversion only. The alternative is converted
  // without it (its deadline aside), without the M55 reading hypotheses and with no more of the
  // lattice than those first paths of stage 1.
  CandidatesResult QueryAmbiguousCandidatesEx(
      const std::string& kana, const std::vector<std::string>& alternatives,
      const std::string& context, uint64_t now_epoch_sec, const std::atomic<bool>* cancel,
      uint32_t max_candidates = 0, const InferenceTelemetry* telemetry = nullptr,
      const TagBoosts* tag_boosts = nullptr, const MixedConversionOptions* mixed = nullptr);
  // The normalized model score (ZenzaiModelConverter's 0.3 to 1.4 band) by which
  // another reading must beat the typed one, so a near tie keeps the typed one.
  static constexpr double kAmbiguousReadingModelMargin = 0.05;
  // How many of the typed reading's candidates stay in the window after a switch.
  static constexpr size_t kAmbiguousReadingTypedKept = 3;
  // How many of the alternative's lattice paths follow kana's candidates when
  // neither reading is a word as a whole (DEV-2366).
  static constexpr size_t kAmbiguousReadingLatticePaths = 3;

  // Exact dictionary surface lookup. Empty means no known reading.
  std::string ReverseConvert(const std::string& surface, uint64_t now_epoch_sec);

  std::vector<core::Candidate> QueryPredictions(const std::string& kana, const std::string& context,
                                                uint64_t now_epoch_sec,
                                                const std::atomic<bool>* cancel = nullptr,
                                                const InferenceTelemetry* telemetry = nullptr);
  std::vector<core::Candidate> QueryCorrections(const std::string& kana, const std::string& context,
                                                const std::string& rejected_surface,
                                                uint64_t now_epoch_sec);
  // observation_id is the TIP-side idempotency key (DEV-554). A non-empty id
  // that was already applied is ignored so a resend after a pipe drop does not
  // count the same commit twice; an empty id disables dedupe (legacy TIP).
  // Returns false when the observation was dropped as a duplicate.
  // app_name is the executable that took the text. It reaches only the typo
  // record (typo-correction-learning-spec §12.12), never a learning row.
  // left_context, the committed text before it, feeds the M54 context hash.
  // Both may be empty.
  // A commit that starts a learning store save leaves the write to `save` when given, so that the
  // caller lets go of its own locks first; otherwise it writes before it returns. The same goes
  // for the two commits below.
  bool CommitObservation(const std::string& reading, const std::string& surface,
                         uint64_t now_epoch_sec, const std::string& observation_id = {},
                         const std::string& app_name = {}, const std::string& left_context = {},
                         const ipc::CommitObservationRequest* exposure = nullptr,
                         const std::string* payload = nullptr, std::string_view client_id = {},
                         const Dispatcher* connection = nullptr,
                         const ipc::CommitObservationRequest* observation = nullptr,
                         bool record_typo_patterns = true, PendingLearningSave* save = nullptr);
  bool CommitSegmentsObservation(const ipc::CommitSegmentsObservationRequest& request,
                                 uint64_t now_epoch_sec, const Dispatcher* connection = nullptr,
                                 bool record_typo_patterns = true,
                                 PendingLearningSave* save = nullptr);
  // M35: records one observed (mistyped reading -> retyped reading) pair.
  // Saved by count and time like the learning store (section 12.8 and
  // user-learning-enhancement-spec section 3.1.1). Returns false when there is
  // no store, or when the store refused the pair (accept filters, suspended
  // writes).
  bool ObserveTypo(const std::string& wrong_reading, const std::string& correct_reading,
                   uint64_t now_epoch_sec);
  // M54 correction (user-learning-enhancement-spec section 4, DEV-1529).
  // Without selected_surface it is an immediate Backspace: only
  // correction_reject is recorded and the converter is left alone. With it, a
  // reconversion records correction_accept and correction_reject and commits
  // the selected surface. app_name, left_context and observation_id work as in
  // CommitObservation. Returns false when the call was dropped as a duplicate.
  bool CommitCorrection(const std::string& reading, const std::string& rejected_surface,
                        const std::optional<std::string>& selected_surface, uint64_t now_epoch_sec,
                        const std::string& observation_id = {}, const std::string& app_name = {},
                        const std::string& left_context = {},
                        const ipc::CommitCorrectionRequest* exposure = nullptr,
                        const Dispatcher* connection = nullptr,
                        const std::optional<std::string>& target_observation_id = {},
                        bool record_typo_patterns = true, PendingLearningSave* save = nullptr);
  bool FlushLearningStore();

  // M49 learning data management (DEV-1190, learning-data-management-spec
  // section 4). Each call takes every store lock it needs at once and
  // persists the stores it changed before it returns.
  // StoreUnavailable: a user dictionary of version 3 or later, left as it is
  // (user-dictionary-pos-spec section 3.2).
  enum class ForgetOutcome { NotFound, Forgotten, SaveFailed, StoreUnavailable };
  LearningDataPage ListLearningEntries(LearningDataStore store, const std::string& query,
                                       size_t offset, size_t limit);
  ForgetOutcome ForgetLearningEntry(LearningDataStore store, const std::string& id);
  // The TIP's Ctrl+Shift+Backspace: the kana pair, also removed from the M7 file.
  ForgetOutcome ForgetLearningPair(const std::string& reading, const std::string& surface,
                                   const Dispatcher* connection = nullptr);
  LearningExportResult ExportLearningData(const std::vector<LearningDataStore>& selected,
                                          const std::filesystem::path& destination, bool encrypt,
                                          const BackupManifest& meta);
  LearningImportResult ImportLearningData(const std::vector<LearningDataStore>& selected,
                                          const std::filesystem::path& source,
                                          learning::ImportConflictPolicy policy);
  // Empties one store on disk and in memory (learning-data-management-spec
  // section 4.6). "learning" covers every learning channel and the M7 file.
  // On SaveFailed the in-memory contents are put back as they were.
  enum class ResetOutcome { Reset, Unavailable, SaveFailed };
  ResetOutcome ResetLearningStore(LearningDataStore store);
  // The ingestion is serialized with a reset by the history lock, and its save by the turn of the
  // new words, so a reset after the ingestion is never undone by that save. A failed save retains
  // valid ingested words in memory for the next retry.
  bool IngestTrendingWords(const std::vector<learning::AutoWord>& words, uint64_t now_epoch,
                           bool auto_promote);
  // Cancelled when still_current is false under the same lock, before anything changes,
  // so a reset that follows a cancellation never sees these words afterwards.
  enum class TrendingIngestOutcome { Saved, Cancelled, SaveFailed };
  TrendingIngestOutcome IngestTrendingWords(const std::vector<learning::AutoWord>& words,
                                            uint64_t now_epoch, bool auto_promote,
                                            const std::function<bool()>& still_current);

  // learning-data-management-spec §15: the persona of the kana learning store, computed
  // by the learning flush worker at startup and every kPersonaRefreshInterval.
  struct PersonaSnapshot {
    learning::Persona persona;
    uint64_t computed_at_epoch_sec{};
  };
  static constexpr std::chrono::hours kPersonaRefreshInterval{24};
  // nullopt without a learning store. Computes now when the worker has not yet.
  std::optional<PersonaSnapshot> CurrentPersona();
  // Recomputes immediately (tests, and the worker).
  void RefreshPersona();
  // Encryption of backup archive entries; DPAPI unless a test injects a key.
  void SetBackupCrypto(const learning::ByteCrypto* crypto);

  void ApplyConfig(const EngineConfig& config);
  // Uses only the data-index lock, never the model conversion lock.
  std::vector<core::Candidate> QueryRewriters(const RewriterConfig& config,
                                              const std::string& reading,
                                              const std::string& trigger,
                                              std::vector<core::Candidate> ordinary,
                                              size_t max_candidates);

  BackendKind backend() const;
  EngineConfig config() const;
  EngineHealthSnapshot health_snapshot() const;
  bool model_loaded() const;
  bool model_preload_in_progress() const;
  std::optional<std::string> last_error() const;
  std::optional<std::string> effective_last_error() const;
  std::optional<ZenzaiDecodeStats> last_zenzai_decode_stats() const;
  // Threads the loaded Zenzai model decodes with; nullopt without a loaded model.
  std::optional<int32_t> model_thread_count() const;

  // M47 section 8.5.1. The engine drives the model rows itself from its load
  // outcomes; the Host drives SafeMode. The transport rows describe what the
  // TIP sees and are not driven here.
  std::optional<HealthTransition> ApplyHealthEvent(HealthEvent event);
  // Startup only: resumes SafeMode persisted by an earlier process.
  void RestoreHealthState(HealthState state);
  HealthState health_state() const;

 private:
  // What of the lattice (docs/lattice-conversion-spec.md section 3) a request gets.
  enum class LatticeUse {
    // Stages 1 and 2, the path through a conjugated user word and the M55 hypotheses' words.
    All,
    // QueryAmbiguousCandidatesEx's alternative (DEV-2101): none of them.
    None,
    // The same alternative when neither reading is a word as a whole (DEV-2366): stage 1's first
    // kAmbiguousReadingLatticePaths paths only.
    OtherReadingPaths,
  };
  CandidatesResult QueryCandidatesExImpl(const std::string& kana, const std::string& context,
                                         uint64_t now_epoch_sec, const std::atomic<bool>* cancel,
                                         uint32_t max_candidates, bool live,
                                         const InferenceTelemetry* telemetry,
                                         const TagBoosts* tag_boosts = nullptr,
                                         const MixedConversionOptions* mixed = nullptr,
                                         LatticeUse lattice_use = LatticeUse::All);
  // QueryCandidatesEx with `lattice_use` instead of all of the lattice.
  CandidatesResult QueryFilteredCandidates(const std::string& kana, const std::string& context,
                                           uint64_t now_epoch_sec, const std::atomic<bool>* cancel,
                                           uint32_t max_candidates, bool live,
                                           const InferenceTelemetry* telemetry,
                                           const TagBoosts* tag_boosts,
                                           const MixedConversionOptions* mixed,
                                           LatticeUse lattice_use);
  // Whether `kana` as a whole is a word: an exact hit of the dictionary layers, the user
  // dictionary or a confirmed auto-word, as QueryCandidatesExImpl looks them up.
  bool ReadingIsAWord(const std::string& kana, uint64_t now_epoch_sec);
  // The lattice N-best of `kana` as candidates (docs/lattice-conversion-spec.md section 3.4),
  // with the search's status for the logs of section 3.6. A non-empty `remaining_reading` makes
  // them the candidates of `kana` as a first segment (segment-editing-spec section 5.3).
  // `alternative_paths` is the search's LatticeQuery::alternative_paths (section 6.2).
  std::vector<core::Candidate> LatticeCandidatesLocked(
      const std::string& kana, const std::string& remaining_reading, size_t max_paths,
      size_t alternative_paths, const std::atomic<bool>* cancel,
      std::optional<std::chrono::steady_clock::time_point> deadline,
      core::LatticeStatus& status) const;
  // Logs the static layers whose CONN the lattice does not use (section 3.6): `layer` only,
  // or every layer.
  void LogLatticeConnectionsLocked(std::optional<learning::LayerId> layer = std::nullopt) const;
  // docs/user-dictionary-pos-spec.md section 5.2: the one candidate of the path through a
  // conjugating user dictionary word on a request the model answered, whose best Model
  // candidate scored `model_best`. nullopt without such a path, when the forward pass stopped,
  // or when the path costs more than T above the best path of any kind.
  std::optional<core::Candidate> UserWordPathLocked(
      const std::string& kana, double model_best, const std::atomic<bool>* cancel,
      std::chrono::steady_clock::time_point deadline) const;
  // Section 4.6: a warning, without a word or reading, when the last build of the forms left
  // some out at the limit.
  void LogUserWordFormsLocked() const;
  RewriterData rewriter_data_;
  // M36-A section 4-3: shape and dictionary-membership filters that decide
  // whether a committed (reading, surface) pair is an unknown word worth mining.
  // Holds state_mutex_ for the dictionary lookups.
  bool IsMiningCandidateLocked(const std::string& reading, const std::string& surface) const;
  // Counts the observation and, when a save is due, starts it into `save`. While another save runs
  // or is waited for, the flush worker is asked for it instead.
  void NoteLearningMutationLocked(uint64_t now_epoch_sec, PendingLearningSave& save);
  bool NoteObservationIdLocked(const std::string& observation_id);
  // The dictionary store for the path; it reloads when its files change.
  std::shared_ptr<EnglishDictionaryStore> EnglishDictionaryFor(const std::string& utf8_path);
  // DEV-1740: the stores a reset or a retract reaches, the one in use first.
  // With the default path, also the side not in use (the user's files or
  // english-words.bundled.*) when it holds runtime additions.
  std::vector<std::shared_ptr<EnglishDictionaryStore>> EnglishDictionariesToErase(
      const std::string& utf8_path);
  // DEV-1600: the AutoWord reset's erasure of the English dictionary's
  // runtime additions. true when there is nothing to erase.
  bool ResetEnglishRuntimeAdditions();
  // The turns to save the English learning and the new words that an erasure of `store` holds, so
  // that a save of what it erases ends before it and none starts until it is done. Taken before
  // learning_history_mutex_: a save that waits for its turn holds up no commit.
  struct SaveTurns {
    std::unique_lock<std::mutex> english;
    learning::AutoWordStore::SaveTurn auto_words;
  };
  SaveTurns TakeSaveTurnsFor(LearningDataStore store);
  // Saves the English store when it is dirty, in its turn, from a copy taken under
  // english_mutex_, and logs a failure, which leaves it dirty (learning-data-management-spec
  // section 11.1). The caller holds no engine mutex, and has no learning store save of its own
  // that has started and is not written.
  bool SaveEnglishStore(std::chrono::milliseconds retry_budget);
  // The same for the new words. Both also return true while HoldLearningSaves holds them: no
  // request changes the stores before the Host serves.
  bool SaveAutoWords(learning::AutoWordStore& store);
  // SaveAutoWords for the store in use, if any.
  bool SaveAutoWordStore();
  // M63-B section 11: the keys of `shown` a non-English commit of
  // chosen_surface records as negative observations. Looks the dictionary up;
  // call it before taking any engine mutex.
  std::vector<std::string> RejectedEnglishKeys(const std::vector<ipc::CandidateField>& shown,
                                               std::string_view chosen_surface);
  // Writes the negative observations of `rejected` and lifts those of
  // `released`, then bounds the store. Holds english_mutex_.
  // Drops what IsEnglishSuppressed answers under contention; called wherever
  // the English store may lose a negative observation (prune, forget, reset,
  // import). Takes the cache lock only.
  void ClearEnglishSuppressedCache();
  void ApplyEnglishNegativesLocked(const std::vector<std::string>& rejected,
                                   const std::vector<std::string>& released, uint64_t now_epoch_sec,
                                   size_t max_records, double min_weight);
  void ObserveTinyRerankerFeaturesLocked(std::vector<core::Candidate>& candidates,
                                         const std::atomic<bool>* cancel,
                                         std::span<const reranker::UserSignals> user) const;
  void ApplyTinyRerankerLocked(std::vector<core::Candidate>& candidates, bool secure,
                               const std::atomic<bool>* cancel,
                               reranker::TinyRerankerRuntime::Deadline deadline,
                               const reranker::TinyRerankerBatch& batch);
  reranker::UserSignals TinyUserSignalsLocked(const std::string& reading,
                                              const std::string& surface, uint16_t category_mask,
                                              uint64_t now_epoch_sec) const;
  std::vector<reranker::UserSignals> TinyUserSignalsForCandidatesLocked(
      const std::vector<core::Candidate>& candidates, uint64_t now_epoch_sec,
      const DictionaryCategoryMasks& categories = {}) const;
  bool ExposureAllowedLocked() const;
  void SyncExposurePolicyLocked();
  void InvalidateExposuresLocked();
  void PruneExpiredExposuresLocked(std::chrono::steady_clock::time_point now);
  void LogExposureSkipped(std::string_view reason) const;
  struct CachedTypoWords {
    std::string typed_reading;
    std::vector<CandidatesResult::TypoWord> words;
    std::chrono::steady_clock::time_point expires;
  };
  struct CommittedTypoWord {
    std::string typed_reading;
    CandidatesResult::TypoWord word;
    std::optional<int64_t> pattern_id;
    bool correction_matched{};
  };
  struct TypoCommit {
    std::string observation_id;
    std::vector<CommittedTypoWord> words;
    std::vector<int64_t> r1_patterns;
  };
  struct TypoConnectionState {
    uint64_t generation{};
    std::deque<CachedTypoWords> candidates;
    TypoCommit current;
    TypoCommit previous;
  };
  TypoCommit* BeginTypoCommitLocked(const Dispatcher* connection,
                                    const std::string& observation_id);
  std::string MatchTypoCommitLocked(const Dispatcher* connection, TypoCommit* commit,
                                    const std::string& reading, const ipc::CandidateField& chosen,
                                    const std::vector<ipc::CandidateField>& shown,
                                    const std::string& context_hash, const std::string& app_name,
                                    uint64_t now_epoch_sec, bool record_patterns,
                                    bool& flush_patterns);
  std::string MatchTypoCorrectionLocked(const Dispatcher* connection, const std::string& reading,
                                        const std::string& surface, bool undo,
                                        const std::optional<std::string>& target_observation_id,
                                        const std::string& context_hash,
                                        const std::string& app_name, uint64_t now_epoch_sec,
                                        bool record_patterns, bool& flush_patterns);
  // app_name is the process name of the request; the event keeps it only when
  // typo_record_app_name is on (section 12.12).
  std::optional<int64_t> RecordTypoPatternLocked(
      const CandidatesResult::TypoWord& word, const std::string& typed_reading,
      const std::string& context_hash, const std::string& app_name, uint64_t now_epoch_sec,
      learning::TypoPatternOutcome outcome, bool record_patterns, bool& flush_patterns);
  void ClearTypoLearningLocked();
  void PruneExpiredTypoWordsLocked(std::chrono::steady_clock::time_point now);
  std::optional<std::chrono::steady_clock::time_point> TypoWordsExpiryLocked() const;
  const char* RecordExposureLocked(const ipc::CommitObservationRequest& request,
                                   const std::string& payload, std::string_view client_id);
  const char* RecordExposureCorrectionLocked(const ipc::CommitCorrectionRequest& request);
  std::chrono::steady_clock::time_point ExposureNowLocked() const;
  void LogTinyRerankOutcome(reranker::TinyRerankOutcome outcome) const;
  std::vector<core::Candidate> ApplyRerankerOrRaw(const std::string& kana,
                                                  std::vector<core::Candidate> candidates,
                                                  uint64_t now_epoch_sec,
                                                  const std::atomic<bool>* cancel = nullptr);
  void ApplyConfigLocked(const EngineConfig& config);
  void MirrorModelRuntimeErrorLocked(const std::shared_ptr<core::IConverter>& converter);
  std::optional<HealthTransition> ApplyHealthEventLocked(HealthEvent event);
  void NoteModelLoadFailedLocked();
  // Takes user_dict_writer_mutex_ itself; the caller holds no engine mutex.
  bool EditUserDictionary(const std::function<bool(learning::UserDictionary&)>& edit,
                          const UserDictionaryEditOptions& options);
  // The learning data view over every store; callers hold all store locks.
  LearningDataStores LearningDataStoresLocked();
  using LearningSnapshots =
      std::vector<std::pair<learning::LearningStore*, learning::LearningStore>>;
  LearningSnapshots SnapshotLearningStoresLocked();
  bool SaveLearningSnapshots(LearningSnapshots& snapshots);
  void PublishLearningSnapshotsLocked(LearningSnapshots& snapshots);
  ForgetOutcome ForgetPairSnapshot(learning::LearningStore& store, const std::string& reading,
                                   const std::string& surface,
                                   std::optional<std::string_view> exposure_reading = {});
  bool ShouldFlushLearningStoreLocked(uint64_t now_epoch_sec) const;
  // One save of the learning store (learning-data-management-spec section 11.1): Begin copies the
  // store under state_mutex_ and returns false when nothing is unsaved; Complete writes the copy,
  // takes state_mutex_ only to put the result back, and returns false when the save failed. The
  // caller of Begin checked that no save runs and no erasure holds the stores, and the caller of
  // Complete holds no engine mutex.
  bool BeginLearningSaveLocked(PendingLearningSave& save);
  bool CompleteLearningSave(PendingLearningSave& save, std::chrono::milliseconds retry_budget);
  // Have `save` write the English learning or the new words, which the caller changed.
  void NoteEnglishChange(PendingLearningSave& save);
  void NoteAutoWordChange(PendingLearningSave& save, learning::AutoWordStore& store);
  // Whether a commit and the flush worker have to leave a save for later. While the saves are held,
  // Begin itself leaves it, for the callers that do not ask.
  bool LearningSaveBlockedLocked() const;
  std::optional<std::chrono::steady_clock::time_point> LearningFlushDueLocked() const;
  void ClearUnsavedObservationsLocked();
  // Saves what is unsaved, after the save that runs now if any. Requests with a time limit pass
  // zero: they try once and keep the store dirty. Shutdown and explicit flushes retry conflicts.
  // False when the save failed or an erasure is writing. The caller holds no engine mutex.
  bool SaveLearningStore(std::chrono::milliseconds retry_budget);
  // Takes state_mutex_ and `others` once no learning save runs. Commits and the flush worker start
  // none while this waits, so a run of commits cannot keep it from getting there.
  template <typename... Mutexes>
  std::tuple<std::unique_lock<std::mutex>, std::unique_lock<Mutexes>...> LockWithoutLearningSave(
      Mutexes&... others);
  // The same for learning_history_mutex_, for a caller that will wait for a save with it held. A
  // commit may take that mutex again before it writes the save it started, so waiting for that save
  // with the mutex held would never end; commits start none once this returns.
  std::unique_lock<std::mutex> LockHistoryWithoutLearningSave();
  void LiftLearningSaveBarLocked();
  void RecordLearningSaveFailureLocked();
  // Logs learning_save_slow with the time of each stage when the save took too long.
  void LogSlowLearningSave(const learning::SaveStageTimings& timings, bool saved) const;
  void RecordUserDictionaryFailureLocked(const char* error);
  void LearningFlushWorker();
  // The typo store's share of the flush rules. The Locked one expects
  // typo_store_mutex_ held; FlushTypoStore takes it. Neither takes
  // state_mutex_. A deferred save also returns true.
  bool SaveTypoStoreLocked();
  bool FlushTypoStore();
  // With learning_history_mutex_ held, takes ownership of typo_lock and
  // releases it during the V2 write. A null entry selects a full reset.
  learning::TypoForgetResult DeleteTypoV2(std::unique_lock<std::mutex> typo_lock,
                                          const LearningDataEntry* entry, uint64_t now_epoch_sec);
  // Whether the typo store has unsaved data eligible for a flush. Returns false
  // while a deletion writes or the store is blocked. Expects typo_store_mutex_ held.
  bool TypoSavePendingLocked() const;
  // Asks the flush worker to save the typo store after
  // learning_flush_interval_sec; takes state_mutex_ alone.
  void ScheduleTypoFlush();
  ResetOutcome ResetLearningChannels();
  void RefreshPersonaLocked();
  void RefreshDictionaryLocked();
  void ApplyDictionaryConfigLocked();

  std::shared_ptr<core::IConverter> fallback_converter_;
  std::shared_ptr<core::IConverter> model_converter_;
  std::shared_ptr<core::IConverter> active_converter_;
  learning::LearningStore* store_;
  learning::Reranker reranker_;
  reranker::TinyRerankerRuntime tiny_reranker_;
  bool tiny_reranker_privacy_secure_{};
  struct CachedExposure {
    std::string id;
    std::string client_id;
    std::string left_context_hash;
    std::vector<ipc::CandidateField> candidates;
    std::vector<std::optional<std::array<float, 12>>> features;
    std::chrono::steady_clock::time_point expires;
  };
  learning::RerankerTraceStore* exposure_trace_store_{};
  bool exposure_learning_allowed_{true};
  uint64_t exposure_generation_{};
  std::deque<CachedExposure> exposures_;
  std::function<std::chrono::steady_clock::time_point()> exposure_clock_for_tests_;
  learning::UserDictionary* user_dict_{nullptr};
  // Written under both state_mutex_ and typo_store_mutex_, so either lock
  // reads it.
  learning::TypoLearningStore* typo_store_{nullptr};
  learning::AutoWordStore* auto_word_store_{nullptr};
  const learning::ByteCrypto* backup_crypto_{nullptr};
  // Guards the English store and the English dictionary cache. Only the
  // learning data operations hold it together with state_mutex_ (taken at
  // once, without an order); the conversion path takes it alone.
  mutable std::mutex english_mutex_;
  learning::LearningStore* english_store_{nullptr};
  // The turn to save the English store. A save holds it from its copy to its result, and an
  // erasure of the learning until it is done, so an older copy never replaces a newer file and
  // nothing erased is written back. Taken before learning_history_mutex_, like the turn of the
  // AutoWordStore and before that one.
  std::mutex english_save_mutex_;
  // M63-B: the keys IsEnglishSuppressed last found suppressed, for the
  // keystrokes that come while a commit holds english_mutex_. Its own lock,
  // taken after english_mutex_ or alone.
  std::mutex english_suppressed_cache_mutex_;
  std::unordered_set<std::string> english_suppressed_cache_;
  // The dictionary cache has its own lock so a reload never blocks learning.
  std::mutex english_dictionary_mutex_;
  std::shared_ptr<EnglishDictionaryStore> english_dictionary_;
  // The store's key: the configured path, or the bundled base (DEV-1740).
  std::filesystem::path english_dictionary_path_;
  // DEV-1740: read under english_dictionary_mutex_.
  std::filesystem::path bundled_english_dictionary_{BundledEnglishDictionaryPath()};
  std::string default_english_dictionary_path_{kDefaultEnglishDictionaryPath};
  // DEV-1600: raised by each successful AutoWord reset; an English upsert for
  // a word confirmed under an older value is cancelled.
  std::atomic<uint64_t> english_registration_epoch_{0};
  learning::DictionaryStore dictionaries_;
  const learning::UserDictionary* indexed_user_dict_{nullptr};
  uint64_t indexed_user_revision_{};
  bool user_dictionary_enabled_{true};
  // Serializes TypoLearningStore, which keeps no lock of its own. The query
  // path holds it on its own, so the store's disk write does not stall queries
  // that take state_mutex_ several times per request. Writers that need both
  // acquire them together and release the typo lock before ordinary learning I/O.
  // Nothing takes state_mutex_ while holding it.
  mutable std::mutex typo_store_mutex_;
  // Guarded by typo_store_mutex_: the batching of typo saves (count, burst
  // start, the epoch the next save stamps) and the secure suspension, which
  // stops the correction as well (typo-correction-learning-spec section 12.12.2).
  size_t typo_unsaved_observations_{0};
  uint64_t typo_last_observation_epoch_sec_{0};
  std::optional<std::chrono::steady_clock::time_point> last_successful_typo_save_steady_;
  bool typo_writes_suspended_{false};
  // Guarded by typo_store_mutex_. Flush must leave the published DB on disk
  // alone while a V2 deletion writes its replacement.
  bool typo_deletion_writing_{false};
  // Guarded by typo_store_mutex_: the M55 pattern index (DEV-2149 decision 7), the reading pair
  // history (DEV-2406) and the accepts by app (DEV-2425) of the typo store. A query copies the
  // pointers and reads them after letting the lock go. Pattern events and saves go through it;
  // whatever else may change the store's patterns or events drops it.
  TypoLearningCache typo_learning_cache_;
  // The memory-only reply cache and commit records are guarded by state_mutex_.
  std::unordered_map<const Dispatcher*, TypoConnectionState> typo_connections_;
  uint64_t next_typo_capture_generation_{};
  mutable std::mutex state_mutex_;
  mutable std::mutex converter_call_mutex_;
  // Serializes commits with erasure across disk writes and the reset's final
  // state/converter reacquisition. Take before either engine mutex; queries do
  // not take it, and disk I/O never needs converter_call_mutex_.
  std::mutex learning_history_mutex_;
  // Serializes every in-process taker of the user dictionary file lock, so
  // edits of this Host are not lost (DEV-1572). Lock order:
  // learning_history_mutex_ (not taken by AddUserWord / RemoveUserWord), then
  // this, then the file lock, then state_mutex_. Timed, so an edit can give
  // up within its wait budget instead of queueing without bound.
  std::timed_mutex user_dict_writer_mutex_;
  std::function<void()> before_user_dictionary_file_lock_for_tests_;
  size_t user_dict_import_word_limit_{learning::kTextImportMaxWords};
  std::function<void(std::chrono::milliseconds)> before_learning_save_for_tests_;
  std::chrono::milliseconds slow_learning_save_threshold_{200};
  std::chrono::milliseconds stalled_learning_save_threshold_{1000};
  // Saves do not overlap: one starts only while learning_save_running_ is down, and an erasure
  // waits for that and keeps new ones from starting until it is done.
  learning::SaveProgress learning_save_progress_;
  std::function<void(const core::ConversionContext&)> nll_context_observer_for_tests_;
  NllRerankForTests nll_rerank_for_tests_;
  std::function<void(const TypoHypothesisNllObservation&)> typo_hypothesis_nll_observer_;
  TypoHypothesisNllForTests typo_hypothesis_nll_for_tests_;
  TinyRerankerFeatureObserverForTests tiny_reranker_feature_observer_for_tests_;
  // Nanoseconds, set by the constructor; read by every query that falls back from the model.
  std::atomic<int64_t> lattice_fallback_budget_ns_{0};
  // Guarded by state_mutex_.
  std::string bench_instruction_profile_;
  // Written with state_mutex_ and english_mutex_; either protects reads.
  // Background/explicit flushes leave the live snapshot alone during erasure.
  bool learning_erasure_in_progress_{false};
  std::mutex model_load_mutex_;
  std::mutex model_preload_thread_mutex_;
  EngineConfig config_;
  uint64_t nll_config_revision_{};
  logging::RuntimeLogger* runtime_logger_;  // Non-owning; must outlive the engine.
  // Written under state_mutex_; the handshake reads it without the lock.
  std::atomic<bool> model_loaded_{false};
  bool model_preload_in_progress_{false};
  HealthStateMachine health_;
  std::optional<std::string> last_error_;
  std::optional<std::string> model_runtime_error_;
  size_t unsaved_observations_{0};
  std::optional<uint64_t> first_unsaved_observation_epoch_sec_;
  std::optional<uint64_t> last_unsaved_observation_epoch_sec_;
  std::optional<std::chrono::steady_clock::time_point> first_unsaved_observation_steady_;
  std::optional<std::chrono::steady_clock::time_point> last_successful_learning_save_steady_;
  // Bounded ring of recently applied observation ids (DEV-554). Depth covers the
  // resend backlogs of every TIP instance the transport admits at once, so an id
  // is never evicted while its own TIP can still retry it. Not persisted: a Host that crashes after
  // Save() but before the ACK sees the resend as new, which double-counts one commit's weight (see
  // docs/learning-data-management-spec.md, at-least-once section).
  std::deque<std::string> applied_observation_ids_;
  std::unordered_set<std::string> applied_observation_id_set_;
  // Guarded by state_mutex_. A save runs from BeginLearningSaveLocked, which takes the unsaved
  // counts above with it, to the end of CompleteLearningSave, which signals learning_save_cv_.
  bool learning_save_running_{false};
  // How many callers wait in LockWithoutLearningSave or LockHistoryWithoutLearningSave.
  size_t learning_save_bars_{0};
  // A save came due while it was blocked: the flush worker starts it as soon as it may.
  bool learning_save_requested_{false};
  // Raised only before the first request. Atomic, as the English channel reads it under its own
  // mutex.
  std::atomic<bool> learning_saves_held_{false};
  std::condition_variable learning_save_cv_;
  std::optional<PersonaSnapshot> persona_;
  std::optional<std::chrono::steady_clock::time_point> persona_computed_steady_;
  std::condition_variable learning_flush_cv_;
  std::thread learning_flush_thread_;
  std::thread model_preload_thread_;
  bool learning_flush_stop_{false};
  // Guarded by state_mutex_: when the flush worker saves the typo store.
  std::optional<std::chrono::steady_clock::time_point> typo_flush_due_steady_;
};

template <typename... Mutexes>
std::tuple<std::unique_lock<std::mutex>, std::unique_lock<Mutexes>...>
InferenceEngine::LockWithoutLearningSave(Mutexes&... others) {
  std::tuple locks{std::unique_lock(state_mutex_, std::defer_lock),
                   std::unique_lock(others, std::defer_lock)...};
  auto& state_lock = std::get<0>(locks);
  bool barred = false;
  while (true) {
    if constexpr (sizeof...(others) == 0) {
      state_lock.lock();
    } else {
      std::apply([](auto&... each) { std::lock(each...); }, locks);
    }
    if (!learning_save_running_) break;
    if (!barred) ++learning_save_bars_;
    barred = true;
    std::apply([](auto&, auto&... rest) { (rest.unlock(), ...); }, locks);
    learning_save_cv_.wait(state_lock, [this] { return !learning_save_running_; });
    state_lock.unlock();
  }
  if (barred) LiftLearningSaveBarLocked();
  return locks;
}

}  // namespace azookey::host
