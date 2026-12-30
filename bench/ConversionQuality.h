#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "azookey/core/Candidate.h"

namespace azookey::bench {

inline constexpr size_t kConversionQualityCandidateLimit = 5;

struct CandidateMatchMetrics {
  bool exact_match{false};
  bool nfkc_exact_match{false};
  bool acceptable_match{false};
  size_t edit_distance{0};
  size_t reference_length{0};
  size_t nfkc_edit_distance{0};
  size_t nfkc_reference_length{0};
  double cer{0.0};
  double nfkc_cer{0.0};
};

// What the engine's tiny_rerank log lines say (spec section 7). A request the reranker skips (no
// candidates, the model still loading, too little time left) writes no line.
struct TinyRerankTally {
  uint64_t applied{};
  std::map<std::string, uint64_t> not_applied;  // by the line's reason
  // The outcomes of the first lines in order ("applied" or the reason), and of the last one.
  std::vector<std::string> first;
  std::string last;
  uint64_t Lines() const;
  // The requests of `requests` without a line.
  uint64_t Unlogged(uint64_t requests) const;
};
inline constexpr size_t kTinyRerankFirstOutcomes = 10;
TinyRerankTally TallyTinyRerankLog(std::istream& log);
// "requests=N applied=N unlogged=N reasons=R first=O". unlogged is the requests without a line;
// reasons and first are "none" when empty.
std::string FormatTinyRerankTally(const TinyRerankTally& tally, uint64_t requests);

// --tiny-reranker (spec section 7). With it the result records whether the reranker was on, the
// model's SHA-256 and the counts (spec sections 8 and 14.1); without it the result is unchanged.
struct TinyRerankerRun {
  bool enabled{false};
  std::filesystem::path model_path;  // empty when off
  size_t warmup{};
  // The lines and the number of the measured requests, asked for after the last query.
  std::function<std::pair<TinyRerankTally, uint64_t>()> counts;
};

struct ConversionQualityOptions {
  std::filesystem::path eval_path;
  std::filesystem::path output_path;
  std::filesystem::path per_case_path;
  std::filesystem::path baseline_path;
  std::string backend{"cpu"};
  std::string model;
  std::string build_id{"unknown"};
  std::string host_version{"0.1.0"};
  std::string category{"all"};
  std::string decode{"simple"};
  std::string learning_state{"empty"};
  std::string typo_mode{"off"};
  // Compatibility keys of the bundled dictionary run (spec section 14.1): DictionaryBundleSha256
  // of --dict-dir, and whether lattice conversion stage 1 was on.
  std::string dictionary_bundle_sha256{"none"};
  std::string lattice{"off"};
  // Lattice conversion stage 2 (lattice-conversion-spec section 3.3): "off", or "k=<K>;band=<B>"
  // of --lattice-with-model and --lattice-band. A result without the key counts as off.
  std::string lattice_with_model{"off"};
  // --nll-breaker: "product", or "per_request" with the NLL breaker closed before every request.
  // A result without the key counts as product.
  std::string nll_breaker{"product"};
  // --first-clause-probe: "on" when each case also ran its first segment's request, which the
  // case's latency includes. A result without the key counts as off.
  std::string first_clause_probe{"off"};
  // Whether NLL rerank was on (spec section 14.1). A result without the key counts as off.
  std::string nll{"off"};
  // SHA-256 of the bench-only Zenzai profile (spec section 15.5), "none" without one.
  std::string profile_sha256{"none"};
  // Spec section 7, the learned typo store (DEV-2233). typo_learning describes how the snapshot
  // became the store ("none" with the empty store); typo_guards the overridden section 12.11
  // thresholds ("default" without an override). A result without a key counts as these values.
  std::string typo_learning{"none"};
  std::string typo_guards{"default"};
  // DEV-2308 (neural-reranker-nll-spec section B13): "off", or "<typed|hypothesis>;n=<N>;budget=
  // <ms>" of --typo-hyp-nll. A result without the key counts as off.
  std::string typo_hyp_nll{"off"};
  // With a snapshot: the pattern keys (TypoPatternKey) the store learned, the typo rows whose
  // pattern it learned, and the rows whose pattern holds two edits.
  bool typo_snapshot{false};
  std::set<std::string, std::less<>> typo_learned_pattern_keys;
  std::set<std::string, std::less<>> typo_learned_case_ids;
  std::set<std::string, std::less<>> typo_two_edit_case_ids;
  // --typo-snapshot-build: the snapshot this empty-store run writes, and its reference time.
  std::filesystem::path typo_snapshot_build_path;
  uint64_t typo_snapshot_reference_epoch_sec{};
  // What ValidateTypoLearningOptions checks: whether any --typo-learn-* was given, and whether
  // --typo-min-* overrode the section 12.11 thresholds, with the two confidence thresholds the
  // engine then uses (the override, or the engine default for the one not given).
  bool typo_learn_given{false};
  bool typo_guard_override{false};
  double typo_min_confidence_for_ranking{};
  double typo_min_confidence_for_top_candidate{};
  // The personal bench writes --per-case only when the user allowed it (spec section 15.7).
  bool include_personal_text{false};
  size_t beam_width{1};
  size_t n_best{kConversionQualityCandidateLimit};
  size_t max_new_tokens{0};
  size_t prompt_template_version{0};
  size_t thread_count{1};
  size_t batch_size{1};
  size_t iterations{30};
  bool trace{false};
  std::optional<TinyRerankerRun> tiny_reranker;
};

// The debug_info of a candidate the typo correction made (typo-correction-learning-spec section
// 5-2), the mark the TIP renders as a suggestion.
inline constexpr std::string_view kTypoCorrectionDebugInfo = "typo-correction";

// A word of a reading hypothesis the correction found (InferenceEngine::CandidatesResult::
// TypoWord). shown: the conversion's candidates hold it, as the Host's FilterTypoWords keeps it.
struct TypoWordObservation {
  std::string surface;
  std::string reading;
  std::string typo_type;
  std::string observed_pattern;
  std::string intended_pattern;
  bool shown{false};
};

// What the hypothesis words' NLL ordering did on the query (InferenceEngine's
// TypoHypothesisNllObservation): the words in typo_score order and the targets as NLL put them.
struct TypoHypothesisNllDiagnostic {
  std::string reason;
  double latency_ms{};
  struct Word {
    std::string reading;
    bool shown{};
    bool lead{};
    bool eligible{};
    bool target{};
  };
  std::vector<Word> words;
  std::vector<size_t> reordered;  // indices of `words`
};

struct CandidateQueryResult {
  CandidateQueryResult() = default;
  // Implicit, so a query that only has candidates can return them as they are.
  CandidateQueryResult(std::vector<core::Candidate> candidates)
      : candidates(std::move(candidates)) {}

  std::vector<core::Candidate> candidates;
  // Non-empty when the conversion ran on a corrected reading instead of the given one (the v1
  // pair under aggressive, InferenceEngine::CandidatesResult::corrected_reading).
  std::string corrected_reading;
  // Under rank and aggressive, the words of the reading hypotheses.
  std::vector<TypoWordObservation> typo_words;
  // With --typo-hyp-nll, on a query that made hypothesis words.
  std::optional<TypoHypothesisNllDiagnostic> typo_hyp_nll;
  // InferenceEngine::CandidatesResult::model_fell_back, counted into summary.fallback_rate.
  bool model_fell_back{false};
  // InferenceEngine::CandidatesResult::model_deadline_exceeded, counted into summary.timeout_rate.
  bool model_deadline_exceeded{false};
  // InferenceEngine::CandidatesResult::model_decode_stats has a value: the model ran a decode. A
  // run without one has no summary.timeout_rate.
  bool model_decoded{false};
};

// Called with the reading, the left context and the case's raw_keys (empty for a case without
// them, spec section 4.3).
using CandidateQuery =
    std::function<CandidateQueryResult(const std::string&, const std::string&, const std::string&)>;

// Printed on every personal run and on every run with a profile (spec section 15.7).
inline constexpr std::string_view kUnsaltedHashWarning =
    "do not share this result file: eval_dataset_sha256 and profile_sha256 are unsalted "
    "SHA-256 values, so the learning data behind a small store or a short profile can be "
    "guessed by hashing candidate strings";
inline constexpr std::string_view kPersonalTextWarning =
    "--per-case writes the readings and surfaces of your learning data in plain text; the file "
    "is not encrypted and deleting all learning data does not remove it, so delete it yourself";

// Rows, readings and lines left out of the personal bench, by reason (spec section 15.6).
struct PersonalSkipCounts {
  uint64_t malformed_row{};
  uint64_t no_net_commit{};
  uint64_t secure_app{};
  uint64_t app_privacy_mode{};
  uint64_t app_learning_disabled{};
  uint64_t over_max_cases{};
};

// One surface of a reading, summed over its app rows (spec section 15.3).
struct PersonalSurfaceCounts {
  std::string surface;
  uint64_t commit_count{};
  uint64_t reject_count{};
};

struct PersonalEvaluationCase {
  std::string reading;
  std::string expected;
  std::vector<std::string> acceptable;
  std::string category;
  // Every surface left after the exclusions (net committed, offset and net rejected), ordered
  // by surface bytes.
  std::vector<PersonalSurfaceCounts> surfaces;
};

struct PersonalEvaluationInput {
  // In the section 15.3 order.
  std::vector<PersonalEvaluationCase> cases;
  PersonalSkipCounts skipped;
  // Rows read in a form the bench can evaluate; skipped.malformed_row counts the others.
  uint64_t rows_read{};
  // The section 15.7 eval_dataset_sha256.
  std::string dataset_sha256;
};

std::vector<char32_t> DecodeUtf8CodePoints(const std::string& text);
std::string NormalizeNfkc(const std::string& text);
size_t LevenshteinDistance(const std::vector<char32_t>& hypothesis,
                           const std::vector<char32_t>& reference);
CandidateMatchMetrics EvaluateCandidateMatch(const std::string& top1, const std::string& expected,
                                             const std::vector<std::string>& acceptable);
std::string EvaluationDatasetSha256(const std::filesystem::path& path);
// SHA-256 over the .azdic files of `directory`, ordered by file name bytes, each framed as
// file name (UTF-8) + 0x00 + file bytes (spec section 14.1). Throws when there is none.
std::string DictionaryBundleSha256(const std::filesystem::path& directory);
// Whether `text` holds a katakana letter, U+30A1..U+30FA (lattice-conversion-spec section 10.2).
bool ContainsKatakana(const std::string& text);
// The floor(fraction x (n - 1))-th of the n sorted values, 0 when empty (spec section 8).
double LatencyPercentile(std::vector<double> values, double fraction);

// Spec section 7: throws std::invalid_argument when the learned typo store options do not fit the
// run. The bench calls it before it starts the engine; both evaluations call it again.
void ValidateTypoLearningOptions(const ConversionQualityOptions& options, bool personal_eval);

bool RunConversionQualityEvaluation(const ConversionQualityOptions& options,
                                    const CandidateQuery& query, std::string* error);

// The personal regression bench (spec section 15): writes the aggregates to options.output_path
// and the warnings and the names of incompatible baseline keys to `diagnostics`, never a reading,
// a surface or a profile. options.eval_path and options.category are not used.
bool RunPersonalEvaluation(const ConversionQualityOptions& options,
                           const PersonalEvaluationInput& input, const CandidateQuery& query,
                           std::ostream& diagnostics, std::string* error);

}  // namespace azookey::bench
