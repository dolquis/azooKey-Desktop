// The smoke of the operation test (docs/conversion-quality-benchmark-spec.md
// section 16.5): the TIP and an in-process Host without a model, over a pipe,
// on a few sentences and a small table of candidates.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "InteractionDriver.h"

namespace {

using namespace azookey::tsf::test;

std::filesystem::path Fixture(const char* name) {
  return std::filesystem::path(AZOOKEY_INTERACTION_FIXTURE_DIR) / name;
}

InteractionHostOptions SmokeHost() {
  InteractionHostOptions options;
  options.converter_tsv = Fixture("interaction_smoke.tsv");
  return options;
}

std::vector<InteractionResult> RunAll(InteractionHost& host,
                                      const std::vector<InteractionCase>& cases) {
  std::vector<InteractionResult> results;
  for (const auto& item : cases) {
    results.push_back(RunInteractionCase(host, item));
    EXPECT_FALSE(results.back().failed())
        << item.id << ": " << results.back().failure_kind << ": " << results.back().failure_detail;
  }
  return results;
}

TEST(InteractionDriverTest, CountsTheSmokeSentencesTheSameTwice) {
  const auto cases = LoadInteractionCases(Fixture("interaction_smoke.jsonl"));
  ASSERT_EQ(cases.size(), 4u);
  InteractionHost host(SmokeHost());
  const auto first = RunAll(host, cases);
  const auto second = RunAll(host, cases);
  ASSERT_FALSE(HasFailure());
  for (size_t i = 0; i < cases.size(); ++i) {
    EXPECT_EQ(first[i].outcome.counts, second[i].outcome.counts) << cases[i].id;
    EXPECT_EQ(first[i].outcome.unreachable, second[i].outcome.unreachable) << cases[i].id;
    EXPECT_EQ(first[i].loss, (InteractionTextLoss{})) << cases[i].id;
    // Every key of step 1 writes the preedit.
    EXPECT_EQ(first[i].keys_without_write, 0u) << cases[i].id;
    EXPECT_EQ(first[i].preedit_ms.size(),
              JoinSegments(cases[i].segments, &InteractionSegment::keys).size())
        << cases[i].id;
    for (const auto& query : first[i].queries) EXPECT_TRUE(query.learning_allowed);
  }

  const auto& whole = first[0];
  EXPECT_EQ(whole.outcome.unreachable, InteractionUnreachable::None);
  EXPECT_EQ(whole.outcome.counts, InteractionCounts{});
  EXPECT_GT(whole.sentence_ms, 0.0);
  ASSERT_EQ(whole.queries.size(), 1u);
  EXPECT_EQ(whole.queries[0].left_context, "会議は");
  const azookey::ipc::json::Value keys(host.EngineKeys());
  EXPECT_EQ(keys.GetInt("n_best"), whole.queries[0].max_candidates);
  EXPECT_EQ(keys.GetString("typo_hyp_nll"), "off");

  // わたしはいく: Shift+Left twice, down to the second candidate, and the first
  // segment is the context of the rest.
  const auto& resized = first[1];
  EXPECT_EQ(resized.outcome.unreachable, InteractionUnreachable::None);
  EXPECT_EQ(resized.outcome.counts.resizes, 2);
  EXPECT_GE(resized.outcome.counts.candidate_moves, 1);
  EXPECT_EQ(resized.outcome.counts.partial_commits, 1);
  EXPECT_EQ(resized.outcome.counts.deletions + resized.outcome.counts.retypes, 0);
  ASSERT_FALSE(resized.queries.empty());
  EXPECT_EQ(resized.queries.back().reading, "いく");
  EXPECT_EQ(resized.queries.back().left_context, "私は");

  // ねこ / いぬ: 4 Backspaces, then "neko" and Space.
  EXPECT_EQ(first[2].outcome.unreachable, InteractionUnreachable::RetypedSegmentMissing);
  EXPECT_EQ(first[2].outcome.counts.deletions, 4);
  EXPECT_EQ(first[2].outcome.counts.retypes, 5);
  EXPECT_EQ(first[3].outcome.unreachable, InteractionUnreachable::LastSegmentMissing);
}

TEST(InteractionDriverTest, StartsEverySentenceFromEmptyLearningStores) {
  const auto cases = LoadInteractionCases(Fixture("interaction_smoke.jsonl"));
  InteractionHost host(SmokeHost());
  InteractionRunOptions options;
  size_t learned = 0;
  // The commit is observed after the answer to the last query, so wait for it.
  options.before_disconnect = [&] {
    const auto limit = std::chrono::steady_clock::now() + options.wait_limit;
    while ((learned = host.LearnedEntries()) == 0 && std::chrono::steady_clock::now() < limit)
      std::this_thread::yield();
  };
  const auto result = RunInteractionCase(host, cases[1], options);
  EXPECT_FALSE(result.failed()) << result.failure_kind << ": " << result.failure_detail;
  EXPECT_GT(learned, 0u);
  EXPECT_EQ(host.LearnedEntries(), 0u);
}

TEST(InteractionDriverTest, ReportsAFailedSentenceAndGoesOn) {
  auto cases = LoadInteractionCases(Fixture("interaction_smoke.jsonl"));
  cases.resize(2);
  cases[0].segments[0].reading = "あしたわ";
  InteractionHost host(SmokeHost());
  std::vector<InteractionResult> results;
  for (const auto& item : cases) results.push_back(RunInteractionCase(host, item));
  EXPECT_EQ(results[0].failure_kind, "reading_mismatch");
  EXPECT_NE(results[0].failure_detail.find("あしたは"), std::string::npos);
  EXPECT_FALSE(results[1].failed()) << results[1].failure_detail;

  const azookey::ipc::json::Value report(BuildInteractionReport(results, {}, {}, false));
  EXPECT_EQ(report.GetString("policy_version"), "v1");
  const auto* failures = report.GetArray("failures");
  ASSERT_TRUE(failures);
  ASSERT_EQ(failures->size(), 1u);
  EXPECT_EQ(failures->front().GetString("id"), "smoke_whole");
  const auto* summary = report.Find("summary");
  ASSERT_TRUE(summary);
  EXPECT_EQ(summary->GetInt("sentences"), 2);
  EXPECT_EQ(summary->GetInt("failed"), 1);
  // The failed sentence is in neither the sums nor the median.
  EXPECT_EQ(summary->GetInt("committed"), 1);
  EXPECT_EQ(summary->GetInt("unedited"), 0);
  EXPECT_EQ(summary->GetNumber("corrections_median"), results[1].outcome.counts.Total());
}

// DEV-2889: the report itself says that the key state guard failed, so a comparison that does not
// see the exit code can reject it.
TEST(InteractionDriverTest, ReportsWhetherTheKeyStateGuardFailed) {
  for (const bool failed : {false, true}) {
    const azookey::ipc::json::Value report(BuildInteractionReport({}, {}, {}, failed));
    const auto* value = report.Find("key_state_guard_failed");
    ASSERT_TRUE(value);
    EXPECT_EQ(value->AsBool(), failed);
  }
}

TEST(InteractionDriverTest, FailsASentenceWithoutAnAnswerOrWithAHostError) {
  const auto cases = LoadInteractionCases(Fixture("interaction_smoke.jsonl"));
  ASSERT_EQ(cases.size(), 4u);
  auto host_options = SmokeHost();
  host_options.change_window_answer = [](const azookey::ipc::QueryCandidatesRequest& query,
                                         std::optional<azookey::ipc::Envelope>& answer) {
    if (query.reading == "あしたは") {
      answer.reset();
    } else if (query.reading == "ねこいぬ" && answer) {
      azookey::ipc::QueryCandidatesResponse error;
      error.ok = false;
      error.error = "test error";
      answer->payload_json = azookey::ipc::BuildQueryCandidatesResponse(error);
    }
  };
  InteractionHost host(host_options);
  // The whole limit passes once, for the lost answer.
  InteractionRunOptions short_wait;
  short_wait.wait_limit = std::chrono::seconds(5);
  const std::vector<InteractionResult> results = {RunInteractionCase(host, cases[0], short_wait),
                                                  RunInteractionCase(host, cases[2]),
                                                  RunInteractionCase(host, cases[1])};
  EXPECT_EQ(results[0].failure_kind, "candidates_timeout") << results[0].failure_detail;
  EXPECT_EQ(results[1].failure_kind, "host_error") << results[1].failure_detail;
  EXPECT_EQ(results[1].failure_detail, "test error");
  EXPECT_FALSE(results[2].failed()) << results[2].failure_kind << ": " << results[2].failure_detail;

  const azookey::ipc::json::Value report(BuildInteractionReport(results, {}, {}, false));
  const auto* failures = report.GetArray("failures");
  ASSERT_TRUE(failures);
  ASSERT_EQ(failures->size(), 2u);
  EXPECT_EQ(failures->at(0).GetString("kind"), "candidates_timeout");
  EXPECT_EQ(failures->at(1).GetString("kind"), "host_error");
  const auto* summary = report.Find("summary");
  ASSERT_TRUE(summary);
  EXPECT_EQ(summary->GetInt("failed"), 2);
  EXPECT_EQ(summary->GetInt("unreachable"), 0);
  EXPECT_EQ(summary->GetInt("committed"), 1);
  const auto total = results[2].outcome.counts.Total();
  EXPECT_EQ(summary->GetNumber("corrections_median"), total);
  const auto* corrections = summary->Find("corrections");
  ASSERT_TRUE(corrections);
  EXPECT_EQ(corrections->GetInt("total"), total);
}

TEST(InteractionDriverTest, KeepsUnreachableSentencesOutOfTheSums) {
  InteractionResult committed;
  committed.item = {"a", {"general"}, "", {{"a", "あ", "亜"}}};
  committed.outcome.counts = {2, 1, 1, 0, 0};
  committed.sentence_ms = 10.0;
  InteractionResult unreachable = committed;
  unreachable.item.id = "b";
  unreachable.outcome.counts = {30, 0, 0, 0, 0};
  unreachable.outcome.unreachable = InteractionUnreachable::KeyLimit;
  unreachable.late_answers = 1;
  unreachable.model_deadline_answers = 2;
  unreachable.model_error_answers = 3;
  const azookey::ipc::json::Value report(
      BuildInteractionReport({committed, unreachable}, {}, {}, false));
  const auto* summary = report.Find("summary");
  ASSERT_TRUE(summary);
  EXPECT_EQ(summary->GetInt("unreachable"), 1);
  EXPECT_EQ(summary->GetNumber("corrections_median"), 4.0);
  EXPECT_EQ(summary->GetInt("late_answers"), 1);
  EXPECT_EQ(summary->GetInt("model_deadline_answers"), 2);
  EXPECT_EQ(summary->GetInt("model_error_answers"), 3);
  const auto* corrections = summary->Find("corrections");
  ASSERT_TRUE(corrections);
  EXPECT_EQ(corrections->GetInt("total"), 4);
  EXPECT_EQ(corrections->GetInt("candidate_moves"), 2);
}

TEST(InteractionDriverTest, PutsASentenceInTheSubgroupsOfItsSurface) {
  using Groups = std::vector<std::string>;
  EXPECT_EQ(InteractionSubgroups("明日は、（雨）。", "あしたはあめ"), Groups{});
  EXPECT_EQ(InteractionSubgroups("３Ａ", "さんえー"), (Groups{"digit", "latin"}));
  EXPECT_EQ(InteractionSubgroups("a-b", "えーびー"), (Groups{"latin", "symbol"}));
  EXPECT_EQ(InteractionSubgroups("＋", "ぷらす"), Groups{"symbol"});
  EXPECT_EQ(InteractionSubgroups("テスト", "てすと"), Groups{"katakana"});
  // The long sound mark alone is not katakana.
  EXPECT_EQ(InteractionSubgroups("ー", "ー"), Groups{});
  std::string reading;
  for (int i = 0; i < 19; ++i) reading += "あ";
  EXPECT_EQ(InteractionSubgroups("亜", reading), Groups{});
  EXPECT_EQ(InteractionSubgroups("亜", reading + "あ"), Groups{"long"});
}

TEST(InteractionDriverTest, NamesTheBadLineOfTheData) {
  const auto path = std::filesystem::temp_directory_path() /
                    ("azookey-interaction-bad-" + std::to_string(GetCurrentProcessId()) + ".jsonl");
  std::ofstream(path, std::ios::binary)
      << R"({"id": "a", "category": ["general"], "provenance": "authored", "segments": []})";
  try {
    (void)LoadInteractionCases(path);
    ADD_FAILURE() << "a sentence without segments was read";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find(":1: no segments"), std::string::npos) << error.what();
  }
  std::filesystem::remove(path);
}

}  // namespace
