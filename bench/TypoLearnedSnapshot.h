#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/learning/TypoLearningStore.h"

namespace azookey::bench {

// The learned typo store of a bench run (conversion-quality-benchmark-spec section 7): the
// pattern of each typo row's expected word, as the Host's correction made it, fixed in
// bench/data so that every run learns the same store at the same reference time.
struct TypoSnapshotRow {
  std::string id;
  std::string observed_reading;
  // The hypothesis reading of the word (typo_events.corrected_reading).
  std::string corrected_reading;
  std::string selected_surface;
  std::string typo_type;
  std::string observed_pattern;
  std::string intended_pattern;
  // Whether the word was among the conversion's candidates with the empty store, so that a
  // user could have chosen it (the Host records only a shown word, section 12.9.1).
  bool reachable{};
};

struct TypoSnapshot {
  uint64_t reference_epoch_sec{};
  // EvaluationDatasetSha256 of the evaluation data the rows came from.
  std::string eval_dataset_sha256;
  std::vector<TypoSnapshotRow> rows;
};

enum class TypoLearnRows { Reachable, All };
enum class TypoLearnSplit { All, Half };
enum class TypoLearnCount { Pattern, Row };

// How the bench turns a snapshot into store events (--typo-learn-*).
struct TypoLearnPlan {
  uint32_t accepts{3};
  uint32_t rejects{0};
  uint32_t age_days{0};
  TypoLearnRows rows{TypoLearnRows::Reachable};
  TypoLearnSplit split{TypoLearnSplit::All};
  TypoLearnCount count{TypoLearnCount::Pattern};
};

struct TypoLearnedStore {
  // In the order the bench records them.
  std::vector<learning::TypoPatternEvent> events;
  std::set<std::string, std::less<>> learned_pattern_keys;
  // The rows whose pattern the store learned.
  std::set<std::string, std::less<>> learned_case_ids;
  // "sha256:<hex>" over the canonical text of the reference time and the events.
  std::string learning_state;
  // The plan in words, for the result's config.typo_learning.
  std::string description;
};

// The key InferenceEngine's pattern index matches on: typo_type, observed and intended pattern.
std::string TypoPatternKey(std::string_view typo_type, std::string_view observed_pattern,
                           std::string_view intended_pattern);

// Throws std::runtime_error on a malformed snapshot: a header first, then one row per line.
TypoSnapshot ParseTypoSnapshot(std::string_view text);
TypoSnapshot ReadTypoSnapshot(const std::filesystem::path& path);
std::string SerializeTypoSnapshot(const TypoSnapshot& snapshot);

// Throws std::invalid_argument when the plan selects no pattern or learns nothing.
TypoLearnedStore PlanTypoLearnedStore(const TypoSnapshot& snapshot, const TypoLearnPlan& plan);

// Records the events into a store that Load already opened. Returns false when the store refuses
// one of them.
bool RecordTypoLearnedStore(learning::TypoLearningStore& store, const TypoLearnedStore& learned);

}  // namespace azookey::bench
