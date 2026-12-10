#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "TypoLearnedSnapshot.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/TypoPattern.h"

namespace {

using azookey::bench::ParseTypoSnapshot;
using azookey::bench::PlanTypoLearnedStore;
using azookey::bench::SerializeTypoSnapshot;
using azookey::bench::TypoLearnCount;
using azookey::bench::TypoLearnedStore;
using azookey::bench::TypoLearnPlan;
using azookey::bench::TypoLearnRows;
using azookey::bench::TypoLearnSplit;
using azookey::bench::TypoPatternKey;
using azookey::bench::TypoSnapshot;
using azookey::bench::TypoSnapshotRow;
using azookey::learning::TypoPatternOutcome;

constexpr uint64_t kReference = 1'800'000'000;
constexpr uint64_t kDay = 24 * 60 * 60;

TypoSnapshotRow Row(std::string id, std::string observed, std::string intended, bool reachable) {
  TypoSnapshotRow row;
  row.id = std::move(id);
  row.observed_reading = "たべり";
  row.corrected_reading = "たべる";
  row.selected_surface = "食べる";
  row.typo_type = "adjacent_key";
  row.observed_pattern = std::move(observed);
  row.intended_pattern = std::move(intended);
  row.reachable = reachable;
  return row;
}

// Rows 001 and 002 share a pattern; 003 has its own and was not shown; 004 holds two edits.
TypoSnapshot Snapshot() {
  TypoSnapshot snapshot;
  snapshot.reference_epoch_sec = kReference;
  snapshot.eval_dataset_sha256 = std::string(64, 'a');
  snapshot.rows = {Row("typo_001", "i_sub_u", "u_sub_i", true),
                   Row("typo_002", "i_sub_u", "u_sub_i", true),
                   Row("typo_003", "z_sub_x", "x_sub_z", false),
                   Row("typo_004", "z_sub_x+ts_swap", "x_sub_z+st_swap", true)};
  return snapshot;
}

size_t Count(const TypoLearnedStore& learned, TypoPatternOutcome outcome) {
  size_t count = 0;
  for (const auto& event : learned.events) count += event.outcome == outcome ? 1 : 0;
  return count;
}

// Test-only cipher, so the store runs without DPAPI on every platform.
class XorCrypto final : public azookey::learning::ByteCrypto {
 public:
  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    cipher = {0xA5};
    for (uint8_t byte : plain) cipher.push_back(byte ^ 0x5A);
    return true;
  }
  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    if (cipher.empty() || cipher.front() != 0xA5) return false;
    plain.clear();
    for (size_t i = 1; i < cipher.size(); ++i) plain.push_back(cipher[i] ^ 0x5A);
    return true;
  }
};

TEST(TypoLearnedSnapshotTest, SerializedSnapshotParsesBack) {
  const auto snapshot = Snapshot();
  const auto parsed = ParseTypoSnapshot(SerializeTypoSnapshot(snapshot));
  EXPECT_EQ(parsed.reference_epoch_sec, kReference);
  EXPECT_EQ(parsed.eval_dataset_sha256, snapshot.eval_dataset_sha256);
  ASSERT_EQ(parsed.rows.size(), snapshot.rows.size());
  for (size_t i = 0; i < parsed.rows.size(); ++i) {
    EXPECT_EQ(parsed.rows[i].id, snapshot.rows[i].id);
    EXPECT_EQ(parsed.rows[i].observed_pattern, snapshot.rows[i].observed_pattern);
    EXPECT_EQ(parsed.rows[i].intended_pattern, snapshot.rows[i].intended_pattern);
    EXPECT_EQ(parsed.rows[i].selected_surface, snapshot.rows[i].selected_surface);
    EXPECT_EQ(parsed.rows[i].reachable, snapshot.rows[i].reachable);
  }
}

TEST(TypoLearnedSnapshotTest, RejectsMalformedSnapshots) {
  const std::string header =
      R"({"eval_dataset_sha256":"x","format":"azookey-typo-learned-snapshot",)"
      R"("reference_epoch_sec":1800000000,"version":1})"
      "\n";
  const std::string row = R"({"corrected_reading":"a","id":"r","intended_pattern":"u_sub_i",)"
                          R"("observed_pattern":"i_sub_u","observed_reading":"b","reachable":true,)"
                          R"("selected_surface":"c","typo_type":"adjacent_key"})"
                          "\n";
  EXPECT_NO_THROW(ParseTypoSnapshot(header + row));
  EXPECT_THROW(ParseTypoSnapshot(row), std::runtime_error);  // the row is not a header
  EXPECT_THROW(ParseTypoSnapshot(""), std::runtime_error);
  EXPECT_THROW(ParseTypoSnapshot(header + row + row), std::runtime_error);  // duplicate id
  std::string version = header;
  version.replace(version.find("\"version\":1"), 11, "\"version\":2");
  EXPECT_THROW(ParseTypoSnapshot(version + row), std::runtime_error);
  std::string pattern = row;
  pattern.replace(pattern.find("i_sub_u"), 7, "I_sub_u");
  EXPECT_THROW(ParseTypoSnapshot(header + pattern), std::runtime_error);
  std::string type = row;
  type.replace(type.find("adjacent_key"), 12, "keyboard_smash");
  EXPECT_THROW(ParseTypoSnapshot(header + type), std::runtime_error);
  std::string reachable = row;
  reachable.replace(reachable.find("true"), 4, "1");
  EXPECT_THROW(ParseTypoSnapshot(header + reachable), std::runtime_error);
}

TEST(TypoLearnedSnapshotTest, CountsEachPatternOnceUnlessCountingRows) {
  TypoLearnPlan plan;
  plan.accepts = 3;
  plan.rejects = 1;
  const auto by_pattern = PlanTypoLearnedStore(Snapshot(), plan);
  // Reachable rows make two patterns: i_sub_u (001, 002) and the two-edit one (004).
  EXPECT_EQ(by_pattern.learned_pattern_keys.size(), 2u);
  EXPECT_EQ(Count(by_pattern, TypoPatternOutcome::Accept), 6u);
  EXPECT_EQ(Count(by_pattern, TypoPatternOutcome::Reject), 2u);

  plan.count = TypoLearnCount::Row;
  const auto by_row = PlanTypoLearnedStore(Snapshot(), plan);
  // Three reachable rows, as three users' commits would add to the shared pattern.
  EXPECT_EQ(Count(by_row, TypoPatternOutcome::Accept), 9u);
  EXPECT_EQ(Count(by_row, TypoPatternOutcome::Reject), 3u);
  EXPECT_EQ(by_row.learned_pattern_keys, by_pattern.learned_pattern_keys);
  EXPECT_NE(by_row.learning_state, by_pattern.learning_state);
}

TEST(TypoLearnedSnapshotTest, ReachableRowsLeaveAnUnshownPatternOut) {
  TypoLearnPlan plan;
  const auto reachable = PlanTypoLearnedStore(Snapshot(), plan);
  EXPECT_FALSE(reachable.learned_pattern_keys.contains(
      TypoPatternKey("adjacent_key", "z_sub_x", "x_sub_z")));
  EXPECT_FALSE(reachable.learned_case_ids.contains("typo_003"));

  plan.rows = TypoLearnRows::All;
  const auto all = PlanTypoLearnedStore(Snapshot(), plan);
  EXPECT_EQ(all.learned_pattern_keys.size(), 3u);
  EXPECT_TRUE(all.learned_case_ids.contains("typo_003"));
}

TEST(TypoLearnedSnapshotTest, HalfSplitLearnsEveryOtherPatternInKeyOrder) {
  TypoLearnPlan plan;
  plan.rows = TypoLearnRows::All;
  plan.split = TypoLearnSplit::Half;
  const auto first = PlanTypoLearnedStore(Snapshot(), plan);
  const auto second = PlanTypoLearnedStore(Snapshot(), plan);
  // Keys in order: i_sub_u, z_sub_x, z_sub_x+ts_swap; the first and the third are learned.
  EXPECT_EQ(first.learned_pattern_keys.size(), 2u);
  EXPECT_TRUE(first.learned_case_ids.contains("typo_001"));
  EXPECT_TRUE(first.learned_case_ids.contains("typo_002"));
  EXPECT_FALSE(first.learned_case_ids.contains("typo_003"));
  EXPECT_TRUE(first.learned_case_ids.contains("typo_004"));
  EXPECT_EQ(first.learning_state, second.learning_state);
}

TEST(TypoLearnedSnapshotTest, AgeMovesEventsBeforeTheReferenceAndChangesTheState) {
  TypoLearnPlan plan;
  const auto fresh = PlanTypoLearnedStore(Snapshot(), plan);
  for (const auto& event : fresh.events) EXPECT_EQ(event.now_epoch_sec, kReference);
  plan.age_days = 60;
  const auto old = PlanTypoLearnedStore(Snapshot(), plan);
  for (const auto& event : old.events) EXPECT_EQ(event.now_epoch_sec, kReference - 60 * kDay);
  EXPECT_NE(fresh.learning_state, old.learning_state);
  EXPECT_EQ(fresh.learning_state.rfind("sha256:", 0), 0u);
  EXPECT_EQ(fresh.learning_state.size(), 7u + 64u);
  EXPECT_NE(fresh.description.find("accepts=3;rejects=0;age_days=0"), std::string::npos);
}

TEST(TypoLearnedSnapshotTest, RejectsAPlanThatLearnsNothing) {
  TypoLearnPlan plan;
  plan.accepts = 0;
  EXPECT_THROW(PlanTypoLearnedStore(Snapshot(), plan), std::invalid_argument);
  auto unshown = Snapshot();
  for (auto& row : unshown.rows) row.reachable = false;
  EXPECT_THROW(PlanTypoLearnedStore(unshown, TypoLearnPlan{}), std::invalid_argument);
  plan.accepts = 3;
  plan.age_days = static_cast<uint32_t>(kReference / kDay + 1);
  EXPECT_THROW(PlanTypoLearnedStore(Snapshot(), plan), std::invalid_argument);
}

// The store holds the plan's counts, and section 12.9 gives the confidences the calibration
// cells rely on: 3 accepts cross 0.70 fresh but not 60 days later, 8 cross 0.90 fresh.
TEST(TypoLearnedSnapshotTest, RecordedStoreHoldsThePlannedCountsAndConfidence) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("azookey_typo_snapshot_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);
  XorCrypto crypto;
  const auto confidence_after = [&](uint32_t accepts, uint32_t rejects, uint32_t age_days) {
    std::error_code ec;
    std::filesystem::remove_all(dir / "store", ec);
    std::filesystem::create_directories(dir / "store");
    azookey::learning::TypoLearningStore store(dir / "store" / "typo_corrections.tsv", &crypto);
    EXPECT_EQ(store.Load(kReference).mode, azookey::learning::TypoLearningMode::V2);
    TypoLearnPlan plan;
    plan.accepts = accepts;
    plan.rejects = rejects;
    plan.age_days = age_days;
    const auto learned = PlanTypoLearnedStore(Snapshot(), plan);
    EXPECT_TRUE(azookey::bench::RecordTypoLearnedStore(store, learned));
    const auto patterns = store.Patterns();
    EXPECT_EQ(patterns.size(), learned.learned_pattern_keys.size());
    double confidence = 0.0;
    for (const auto& pattern : patterns) {
      EXPECT_EQ(pattern.accept_count, accepts);
      EXPECT_EQ(pattern.reject_count, rejects);
      const auto value = store.PatternConfidence(pattern.id, "", false, kReference);
      EXPECT_TRUE(value.has_value());
      confidence = value.value_or(0.0);
    }
    return confidence;
  };
  // Two accepts stay under minConfidenceForRanking 0.70 (typo spec section 12.16).
  EXPECT_NEAR(confidence_after(2, 0, 0), 0.690, 0.001);
  EXPECT_NEAR(confidence_after(3, 0, 0), 0.741, 0.001);
  EXPECT_NEAR(confidence_after(3, 0, 60), 0.679, 0.001);
  EXPECT_NEAR(confidence_after(8, 0, 0), 0.909, 0.001);
  EXPECT_NEAR(confidence_after(5, 1, 0), 0.750, 0.001);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

}  // namespace
