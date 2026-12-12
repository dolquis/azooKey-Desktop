// M65 stage 1 (docs/lattice-conversion-spec.md sections 3.2 to 3.6): the engine adds the
// lattice's N-best on requests that do not go through the model, with the dictbuild fixture
// lattice/ (今日|は|いい|天気|です is its best path).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../../learning/tests/TestByteCrypto.h"
#include "azookey/core/RomajiKanaConverter.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/ipc/Json.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/logging/RuntimeLogger.h"

namespace engine_lattice_test {
namespace {

using azookey::core::Candidate;
using azookey::core::CandidateSource;
using azookey::host::EngineConfig;
using azookey::host::InferenceEngine;

constexpr uint64_t kNow = 1'700'000'000ULL;
const std::string kSentence = "きょうはいいてんきです";
constexpr std::string_view kLatticePrefix = "lattice;rank=";

std::filesystem::path Fixture(const std::string& name) {
  return std::filesystem::path(AZOOKEY_DICT_FIXTURE) / name;
}

// A temporary path no other test run shares: the time and a counter.
std::filesystem::path UniqueTempPath(const std::string& stem, const std::string& extension) {
  static std::atomic<int> next_id{0};
  return std::filesystem::temp_directory_path() /
         (stem + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
          "_" + std::to_string(next_id++) + extension);
}

// A dict directory holding the fixture's sudachi_lexicon and the given lattice_core.
class LatticeDirectory {
 public:
  LatticeDirectory(const std::string& layer, const std::string& core) {
#ifdef _WIN32
    const auto process_id = _getpid();
#else
    const auto process_id = getpid();
#endif
    path_ = std::filesystem::temp_directory_path() /
            ("azookey_engine_lattice_" + std::to_string(process_id) + "_" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
             std::to_string(next_id_++));
    std::filesystem::create_directories(path_);
    std::filesystem::copy_file(Fixture("lattice/" + layer + ".azdic"),
                               path_ / "sudachi_lexicon.azdic");
    std::filesystem::copy_file(Fixture("lattice/" + core + ".azdic"), path_ / "lattice_core.azdic");
  }
  ~LatticeDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  LatticeDirectory(const LatticeDirectory&) = delete;
  LatticeDirectory& operator=(const LatticeDirectory&) = delete;
  const std::filesystem::path& Path() const { return path_; }

 private:
  std::filesystem::path path_;
  static inline int next_id_ = 0;
};

EngineConfig NoLimitConfig(bool lattice = true) {
  EngineConfig config;
  config.max_candidates = 0;  // N stays at its default of 8 (section 3.5).
  config.lattice.enabled = lattice;
  return config;
}

std::unique_ptr<InferenceEngine> MakeEngine(const EngineConfig& config,
                                            const std::filesystem::path& directory,
                                            bool expect_lattice = true,
                                            azookey::learning::LearningStore* store = nullptr) {
  auto engine = std::make_unique<InferenceEngine>(
      std::make_unique<azookey::core::SimpleConverter>(), store, config);
  const auto results = engine->LoadBundledDictionaryLayers(directory);
  EXPECT_EQ(results.size(), config.lattice.enabled ? 5U : 4U);
  if (config.lattice.enabled) {
    EXPECT_EQ(results.back().name, "lattice_core.azdic");
    EXPECT_EQ(results.back().loaded, expect_lattice) << results.back().error;
  }
  return engine;
}

std::vector<Candidate> LatticeCandidates(const std::vector<Candidate>& candidates) {
  std::vector<Candidate> lattice;
  for (const auto& candidate : candidates)
    if (candidate.debug_info.starts_with(kLatticePrefix)) lattice.push_back(candidate);
  return lattice;
}

std::vector<std::string> Describe(const std::vector<Candidate>& candidates) {
  std::vector<std::string> described;
  for (const auto& c : candidates)
    described.push_back(c.surface + "|" + c.reading + "|" + std::to_string(c.score) + "|" +
                        c.debug_info);
  return described;
}

TEST(EngineLattice, ModelNotLoadedAddsTheNBestInItsScoreBand) {
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  const auto candidates = engine->QueryCandidates(kSentence, "", kNow);
  const auto lattice = LatticeCandidates(candidates);
  ASSERT_GE(lattice.size(), 4U);
  ASSERT_LE(lattice.size(), 8U);
  // Path costs 24500, 27000, 29500, 30500 and C = 10000 (section 3.4).
  const std::vector<std::pair<std::string, double>> expected = {{"今日はいい天気です", 1.0},
                                                                {"今日はいい転機です", 0.75},
                                                                {"京はいい天気です", 0.5},
                                                                {"今日はいいテンキです", 0.4}};
  for (size_t i = 0; i < lattice.size(); ++i) {
    EXPECT_EQ(lattice[i].source, CandidateSource::SystemDictionary);
    EXPECT_EQ(lattice[i].reading, kSentence);
    // No tag of its own; AssignHeuristicTags applies as to the other candidates (section 3.4).
    EXPECT_GE(lattice[i].score, 0.1);
    EXPECT_LE(lattice[i].score, 1.0);
    if (i < expected.size()) {
      EXPECT_EQ(lattice[i].debug_info, std::string(kLatticePrefix) + std::to_string(i + 1));
      EXPECT_EQ(lattice[i].surface, expected[i].first);
      EXPECT_DOUBLE_EQ(lattice[i].score, expected[i].second);
    }
  }
  // The converter's candidates come first (zenzai-inference-spec section 7.1 step 5).
  ASSERT_FALSE(candidates.empty());
  EXPECT_FALSE(candidates.front().debug_info.starts_with(kLatticePrefix));

  // Live conversion takes one path (section 3.5).
  const auto live = engine->QueryCandidatesEx(kSentence, "", kNow, nullptr, 0, true);
  const auto live_lattice = LatticeCandidates(live.candidates);
  ASSERT_EQ(live_lattice.size(), 1U);
  EXPECT_EQ(live_lattice.front().surface, "今日はいい天気です");
}

TEST(EngineLattice, ConfirmedAutoWordsAreNodesUntilForgottenOrRejected) {
  using azookey::host::LearningDataStore;
  using azookey::learning::AutoWordSaveOutcome;
  using azookey::learning::AutoWordState;

  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_TRUE(auto_words.Observe("古美", "こみ", kNow, 1, true));
  ASSERT_TRUE(auto_words.Observe("湖海", "コミ", kNow, 1, true));
  auto_words.Observe("小実", "こみ", kNow, 1, false);
  ASSERT_TRUE(auto_words.Observe("小美", "こみ", kNow, 1, true));
  ASSERT_TRUE(auto_words.Reject("小美", "こみ"));
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path());
  engine->SetAutoWordStore(&auto_words);

  // There is no exact auto-word for the whole reading, and the word starts after the first kana.
  const auto query = [&] { return LatticeCandidates(engine->QueryCandidates("ぬこみ", "", kNow)); };
  const auto has_surface = [](const std::vector<Candidate>& candidates, std::string_view surface) {
    return std::any_of(candidates.begin(), candidates.end(),
                       [&](const Candidate& candidate) { return candidate.surface == surface; });
  };
  const auto initial = query();
  ASSERT_TRUE(has_surface(initial, "ぬ古美"));
  ASSERT_TRUE(has_surface(initial, "ぬ湖海"));
  EXPECT_FALSE(has_surface(initial, "ぬ小実"));
  EXPECT_FALSE(has_surface(initial, "ぬ小美"));

  engine->EnableDictionaryLayer(azookey::learning::LayerId::AutoWords, false);
  const auto disabled = query();
  EXPECT_FALSE(has_surface(disabled, "ぬ古美"));
  EXPECT_FALSE(has_surface(disabled, "ぬ湖海"));
  engine->EnableDictionaryLayer(azookey::learning::LayerId::AutoWords, true);
  EXPECT_TRUE(has_surface(query(), "ぬ古美"));

  const auto page = engine->ListLearningEntries(LearningDataStore::AutoWord, "", 0, 10);
  const auto forgotten = std::find_if(page.entries.begin(), page.entries.end(),
                                      [](const auto& entry) { return entry.surface == "古美"; });
  ASSERT_NE(forgotten, page.entries.end());
  ASSERT_EQ(engine->ForgetLearningEntry(LearningDataStore::AutoWord, forgotten->id),
            InferenceEngine::ForgetOutcome::Forgotten);
  const auto after_forget = query();
  EXPECT_FALSE(has_surface(after_forget, "ぬ古美"));
  ASSERT_TRUE(has_surface(after_forget, "ぬ湖海"));

  // ResolveNewWord reject publishes the new state through this store transaction.
  ASSERT_EQ(auto_words.SetStateAndSave("湖海", "コミ", AutoWordState::Rejected),
            AutoWordSaveOutcome::Changed);
  EXPECT_FALSE(has_surface(query(), "ぬ湖海"));
}

TEST(EngineLattice, ConfirmedAutoWordMatchesAReadingAlias) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_TRUE(auto_words.Observe("提琴", "ゔぁいおりん", kNow, 1, true));
  EXPECT_TRUE(auto_words.LookupConfirmed("ばいおりん").empty());
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path());
  engine->SetAutoWordStore(&auto_words);

  const auto lattice = LatticeCandidates(engine->QueryCandidates("ばいおりん", "", kNow));
  EXPECT_TRUE(std::any_of(lattice.begin(), lattice.end(),
                          [](const Candidate& c) { return c.surface == "提琴"; }));
}

TEST(EngineLattice, OffOrWithoutAUsableLatticeCoreTheCandidatesStayAsBefore) {
  // The same layers on both sides: only lattice_core differs.
  const LatticeDirectory good("sudachi_lexicon", "lattice_core");
  const auto off = MakeEngine(NoLimitConfig(false), good.Path());
  const auto before = off->QueryCandidates(kSentence, "", kNow);
  EXPECT_TRUE(LatticeCandidates(before).empty());

  // Section 3.6: a lattice_core without CMAT leaves the lattice off and nothing else.
  const LatticeDirectory broken("sudachi_lexicon", "core_no_cmat");
  const auto unusable = MakeEngine(NoLimitConfig(), broken.Path(), false);
  EXPECT_EQ(Describe(unusable->QueryCandidates(kSentence, "", kNow)), Describe(before));
  EXPECT_EQ(Describe(unusable->QueryCandidates("てんき", "", kNow)),
            Describe(off->QueryCandidates("てんき", "", kNow)));

  // Over 64 code points: no lattice (section 3.6).
  std::string long_reading;
  for (int i = 0; i < 65; ++i) long_reading += "て";
  const auto on = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  EXPECT_TRUE(LatticeCandidates(on->QueryCandidates(long_reading, "", kNow)).empty());
  EXPECT_FALSE(
      LatticeCandidates(on->QueryCandidates(long_reading.substr(0, 64 * 3), "", kNow)).empty());
}

TEST(EngineLattice, ALayerWhoseConnectionsFailKeepsItsLookupsAndEntersWithDefaultIds) {
  const LatticeDirectory good("sudachi_lexicon", "lattice_core");
  const LatticeDirectory other_space("layer_space", "lattice_core");
  const auto expected = MakeEngine(NoLimitConfig(), good.Path());
  const auto engine = MakeEngine(NoLimitConfig(), other_space.Path());
  // Surfaces the layer's exact lookup supplied, also when a lattice path of the same surface
  // took their place (DedupMergedCandidates keeps "dup:dictionary").
  const auto dictionary_words = [](const std::vector<Candidate>& candidates) {
    std::vector<std::string> words;
    for (const auto& c : candidates)
      if (c.debug_info.find("dictionary") != std::string::npos) words.push_back(c.surface);
    std::sort(words.begin(), words.end());
    return words;
  };
  // The layer's exact lookups and reverse lookups do not change (section 3.6).
  const auto words = dictionary_words(engine->QueryCandidates("てんき", "", kNow));
  EXPECT_EQ(words, dictionary_words(expected->QueryCandidates("てんき", "", kNow)));
  EXPECT_EQ(words, (std::vector<std::string>{"テンキ", "天気", "転機"}));
  EXPECT_EQ(engine->ReverseConvert("天気", kNow), "てんき");
  const auto lattice = LatticeCandidates(engine->QueryCandidates(kSentence, "", kNow));
  ASSERT_FALSE(lattice.empty());
  EXPECT_TRUE(std::any_of(lattice.begin(), lattice.end(),
                          [](const Candidate& c) { return c.surface == "今日はいい天気です"; }));
}

// The lattice paths among `candidates` whose reading is `reading`, as "debug_info|surface".
std::vector<std::string> PathsOf(const std::vector<Candidate>& candidates,
                                 const std::string& reading) {
  std::vector<std::string> paths;
  for (const auto& c : candidates)
    if (c.reading == reading && c.debug_info.starts_with(kLatticePrefix))
      paths.push_back(c.debug_info + "|" + c.surface);
  return paths;
}

// DEV-1773 without a model, after DEV-2101 and DEV-2366: the other reading's words follow the
// typed reading's candidates, and its first stage 1 paths only when neither reading is a word as a
// whole.
TEST(EngineLattice, AnotherReadingGetsItsFirstPathsOnlyWhenNeitherReadingIsAWord) {
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  constexpr size_t kPaths = InferenceEngine::kAmbiguousReadingLatticePaths;
  const std::string kOther = "きょうはいいてんき";
  // Precondition: alone, the lattice splits きょうはいいてんき into more paths than are added.
  const auto alone = PathsOf(engine->QueryCandidates(kOther, "", kNow), kOther);
  ASSERT_GT(alone.size(), kPaths);
  std::vector<std::string> first_paths;
  for (size_t rank = 1; rank <= kPaths; ++rank) {
    const auto prefix = std::string(kLatticePrefix) + std::to_string(rank) + "|";
    const auto path = std::find_if(alone.begin(), alone.end(),
                                   [&](const std::string& p) { return p.starts_with(prefix); });
    ASSERT_NE(path, alone.end()) << rank;
    first_paths.push_back(*path);
  }
  EXPECT_EQ(first_paths.front(), std::string(kLatticePrefix) + "1|今日はいい天気");

  // Neither きょうはいいてんきです nor きょうはいいてんき is a word: the first paths follow the
  // typed reading's candidates, which stay as they were.
  const auto typed = engine->QueryCandidates(kSentence, "", kNow);
  const auto split = engine->QueryAmbiguousCandidatesEx(kSentence, {kOther}, "", kNow, nullptr);
  ASSERT_GE(split.candidates.size(), typed.size());
  for (size_t i = 0; i < typed.size(); ++i)
    EXPECT_EQ(split.candidates[i].surface, typed[i].surface) << i;
  for (size_t i = typed.size(); i < split.candidates.size(); ++i)
    EXPECT_EQ(split.candidates[i].reading, kOther) << split.candidates[i].surface;
  auto added = PathsOf(split.candidates, kOther);
  std::sort(added.begin(), added.end());
  EXPECT_EQ(added, first_paths);

  // A word as the other reading keeps it to the words: てんき is 天気 and 転機, and has paths
  // alone.
  ASSERT_FALSE(PathsOf(engine->QueryCandidates("てんき", "", kNow), "てんき").empty());
  const auto words = engine->QueryAmbiguousCandidatesEx(kSentence, {"てんき"}, "", kNow, nullptr);
  EXPECT_TRUE(PathsOf(words.candidates, "てんき").empty());
  EXPECT_TRUE(std::any_of(words.candidates.begin(), words.candidates.end(), [](const Candidate& c) {
    return c.reading == "てんき" && c.surface == "転機" && c.debug_info.starts_with("dictionary");
  }));

  // So does a word as typed: てんき keeps いいは, no word but a path (いい|は) alone, out.
  ASSERT_FALSE(PathsOf(engine->QueryCandidates("いいは", "", kNow), "いいは").empty());
  const auto typed_word =
      engine->QueryAmbiguousCandidatesEx("てんき", {"いいは"}, "", kNow, nullptr);
  EXPECT_TRUE(std::none_of(typed_word.candidates.begin(), typed_word.candidates.end(),
                           [](const Candidate& c) { return c.reading == "いいは"; }));

  // lattice-conversion-spec section 3.2: the request's own deadline bounds the other reading's
  // lattice too.
  azookey::host::MixedConversionOptions past;
  past.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  const auto late = engine->QueryAmbiguousCandidatesEx(kSentence, {kOther}, "", kNow, nullptr, 0,
                                                       nullptr, nullptr, &past);
  ASSERT_FALSE(late.candidates.empty());
  EXPECT_TRUE(PathsOf(late.candidates, kOther).empty());
}

TEST(EngineLattice, AnotherReadingKeepsItsLatticePathsWithAggressiveTypoCorrection) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::TypoLearningStore typo(directory.Path() / "typo.tsv",
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNow).mode, azookey::learning::TypoLearningMode::V2);

  const std::string other_reading = "きょうはいいてんき";
  const std::string corrected_reading = "きょうはいいでんき";
  auto config = NoLimitConfig();
  config.typo_correction_mode = "aggressive";
  for (uint32_t i = 0; i < config.typo_min_count; ++i)
    ASSERT_TRUE(typo.ObserveReadingPair(other_reading, corrected_reading, kNow));
  const auto engine = MakeEngine(config, directory.Path());
  engine->SetTypoStore(&typo);

  const auto alone = engine->QueryCandidatesEx(other_reading, "", kNow, nullptr);
  ASSERT_EQ(alone.corrected_reading, corrected_reading);

  const auto window =
      engine->QueryAmbiguousCandidatesEx(kSentence, {other_reading}, "", kNow, nullptr);
  EXPECT_FALSE(PathsOf(window.candidates, other_reading).empty())
      << ::testing::PrintToString(Describe(window.candidates));
}

// DEV-1772's item without a model (DEV-2366): naibugenninn's window has 内部原因, under the other
// reading, after ないぶげんにん's candidates. The confirmed auto-words 内部 and 原因 are the
// lattice's nodes; neither reading is a word as a whole.
TEST(EngineLattice, NaibugenninnShowsTheOtherReadingsSentenceAfterTheTypedOnes) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_TRUE(auto_words.Observe("内部", "ないぶ", kNow, 1, true));
  ASSERT_TRUE(auto_words.Observe("原因", "げんいん", kNow, 1, true));
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path());
  engine->SetAutoWordStore(&auto_words);

  const auto readings = azookey::core::RomajiKanaConverter::AmbiguousReadings("naibugenninn", 1);
  ASSERT_EQ(readings, (std::vector<std::string>{"ないぶげんにん", "ないぶげんいん"}));
  const auto typed = engine->QueryCandidates(readings[0], "", kNow);
  const auto window =
      engine->QueryAmbiguousCandidatesEx(readings[0], {readings[1]}, "", kNow, nullptr);
  ASSERT_GE(window.candidates.size(), typed.size());
  for (size_t i = 0; i < typed.size(); ++i)
    EXPECT_EQ(window.candidates[i].surface, typed[i].surface) << i;
  const auto sentence = std::find_if(
      window.candidates.begin() + static_cast<std::ptrdiff_t>(typed.size()),
      window.candidates.end(), [](const Candidate& c) { return c.surface == "内部原因"; });
  ASSERT_NE(sentence, window.candidates.end())
      << ::testing::PrintToString(Describe(window.candidates));
  EXPECT_EQ(sentence->reading, "ないぶげんいん");
  EXPECT_EQ(sentence->source, CandidateSource::SystemDictionary);
  EXPECT_TRUE(sentence->debug_info.starts_with(kLatticePrefix)) << sentence->debug_info;
  EXPECT_LE(PathsOf(window.candidates, "ないぶげんいん").size(),
            InferenceEngine::kAmbiguousReadingLatticePaths);

  // genninn: げんいん is a word, the confirmed auto-word 原因, so it is converted without the
  // lattice (DEV-2101) and 原因 follows as its word. That a word keeps the paths out is checked
  // with てんき in AnotherReadingGetsItsFirstPathsOnlyWhenNeitherReadingIsAWord.
  const auto word_readings = azookey::core::RomajiKanaConverter::AmbiguousReadings("genninn", 1);
  ASSERT_EQ(word_readings, (std::vector<std::string>{"げんにん", "げんいん"}));
  const auto words =
      engine->QueryAmbiguousCandidatesEx(word_readings[0], {word_readings[1]}, "", kNow, nullptr);
  EXPECT_TRUE(std::any_of(words.candidates.begin(), words.candidates.end(), [](const Candidate& c) {
    return c.reading == "げんいん" && c.surface == "原因";
  })) << ::testing::PrintToString(Describe(words.candidates));
}

// DEV-1773 after DEV-2366, without a model: 内部原因 committed once from naibugenninn's window
// (under its own reading, as the TIP reports a window pick) leads the window, ahead of
// ないぶげんにん's candidates, which all stay.
TEST(EngineLattice, ASentenceOfTheOtherReadingCommittedOnceLeadsTheWindow) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_TRUE(auto_words.Observe("内部", "ないぶ", kNow, 1, true));
  ASSERT_TRUE(auto_words.Observe("原因", "げんいん", kNow, 1, true));
  azookey::learning::LearningStore store(directory.Path() / "learning.tsv",
                                         &azookey::learning::test::Crypto());
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path(), true, &store);
  engine->SetAutoWordStore(&auto_words);

  const std::string typed_reading = "ないぶげんにん";
  const std::string other_reading = "ないぶげんいん";
  const auto is_sentence = [&](const Candidate& c) {
    return c.surface == "内部原因" && c.reading == other_reading;
  };
  const auto before =
      engine->QueryAmbiguousCandidatesEx(typed_reading, {other_reading}, "", kNow, nullptr);
  ASSERT_FALSE(before.candidates.empty());
  ASSERT_FALSE(is_sentence(before.candidates.front()));
  ASSERT_TRUE(std::any_of(before.candidates.begin(), before.candidates.end(), is_sentence))
      << ::testing::PrintToString(Describe(before.candidates));

  ASSERT_TRUE(engine->CommitObservation(other_reading, "内部原因", kNow + 1));
  const auto typed = engine->QueryCandidates(typed_reading, "", kNow + 2);
  const auto learned =
      engine->QueryAmbiguousCandidatesEx(typed_reading, {other_reading}, "", kNow + 2, nullptr);
  EXPECT_TRUE(learned.corrected_reading.empty());
  ASSERT_GT(learned.candidates.size(), typed.size())
      << ::testing::PrintToString(Describe(learned.candidates));
  EXPECT_TRUE(is_sentence(learned.candidates.front()))
      << ::testing::PrintToString(Describe(learned.candidates));
  for (size_t i = 0; i < typed.size(); ++i)
    EXPECT_EQ(learned.candidates[i + 1].surface, typed[i].surface) << i;
}

TEST(EngineLattice, TheRequestsOwnDeadlineBoundsTheLattice) {
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  // Section 3.2: no time left (the M63-B extra conversion's deadline, for one) means no lattice.
  azookey::host::MixedConversionOptions past;
  past.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  past.typo_correction = false;
  const auto late =
      engine->QueryCandidatesEx(kSentence, "", kNow, nullptr, 0, false, nullptr, nullptr, &past);
  EXPECT_TRUE(LatticeCandidates(late.candidates).empty());
  azookey::host::MixedConversionOptions future = past;
  future.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  const auto in_time =
      engine->QueryCandidatesEx(kSentence, "", kNow, nullptr, 0, false, nullptr, nullptr, &future);
  EXPECT_FALSE(LatticeCandidates(in_time.candidates).empty());
}

// The options the Dispatcher gives a first segment's request (segment-editing-spec section 5.3);
// an empty remaining reading is an ordinary request converted as typed.
azookey::host::MixedConversionOptions FirstSegment(const std::string& remaining) {
  azookey::host::MixedConversionOptions options;
  options.typo_correction = false;
  options.remaining_reading = remaining;
  return options;
}

std::vector<Candidate> QueryFirstSegment(InferenceEngine& engine, const std::string& reading,
                                         const std::string& remaining) {
  const auto options = FirstSegment(remaining);
  return engine.QueryCandidatesEx(reading, "", kNow, nullptr, 0, false, nullptr, nullptr, &options)
      .candidates;
}

// M66 (segment-editing-spec section 5.3, lattice-conversion-spec section 7.3): with a remaining
// reading, the lattice searches both with a word boundary at e and gives the surfaces before e.
// B(r) enters the costs: お|京 is 4000 behind お|今日 (B(20) - B(10) = 1000) instead of 3000.
TEST(EngineLattice, AFirstSegmentsCandidatesAreItsSurfacesBeforeTheRemainingReading) {
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  const std::string head = "おきょう";
  const std::string rest = "はいいてんきです";
  const auto score_of = [](const std::vector<Candidate>& lattice, const std::string& surface) {
    const auto found = std::find_if(lattice.begin(), lattice.end(),
                                    [&](const Candidate& c) { return c.surface == surface; });
    return found == lattice.end() ? -1.0 : found->score;
  };

  // Without the remaining reading: the first segment's reading alone (path costs 13500, 16500).
  const auto alone = LatticeCandidates(QueryFirstSegment(*engine, head, ""));
  ASSERT_GE(alone.size(), 2U);
  EXPECT_EQ(alone[0].surface, "お今日");
  EXPECT_DOUBLE_EQ(alone[0].score, 1.0);
  EXPECT_DOUBLE_EQ(score_of(alone, "お京"), 0.7);

  // Path costs 31000 and 35000: each adds B of its last word's right id.
  const auto first = LatticeCandidates(QueryFirstSegment(*engine, head, rest));
  ASSERT_GE(first.size(), 2U);
  ASSERT_LE(first.size(), 8U);
  EXPECT_EQ(first[0].surface, "お今日");
  EXPECT_DOUBLE_EQ(first[0].score, 1.0);
  EXPECT_DOUBLE_EQ(score_of(first, "お京"), 0.6);
  for (size_t i = 0; i < first.size(); ++i) {
    // Section 3.4 with the first segment's reading as the request's (segment-editing 5.3).
    EXPECT_EQ(first[i].reading, head);
    EXPECT_EQ(first[i].source, CandidateSource::SystemDictionary);
    EXPECT_EQ(first[i].debug_info, std::string(kLatticePrefix) + std::to_string(i + 1));
    EXPECT_EQ(first[i].surface.find("は"), std::string::npos) << first[i].surface;
  }

  // Up to 64 code points together: still together. Over 64: the first segment alone, which is
  // searched without the alternative paths of section 3.5, so its candidates are those of the
  // reading alone but for them. おきょう has no alternative path that its two paths do not
  // already hold (AFirstSegmentSearchedAloneTakesNoAlternativePaths covers one that it has).
  const auto padded = [&](size_t total) {
    std::string padding;
    for (size_t i = 4 + 8; i < total; ++i) padding += "て";
    return rest + padding;
  };
  EXPECT_DOUBLE_EQ(
      score_of(LatticeCandidates(QueryFirstSegment(*engine, head, padded(64))), "お京"), 0.6);
  EXPECT_EQ(Describe(LatticeCandidates(QueryFirstSegment(*engine, head, padded(65)))),
            Describe(alone));
}

// segment-editing-spec section 10: a request without the remaining reading keeps its candidates.
TEST(EngineLattice, ARequestWithoutTheRemainingReadingKeepsItsCandidates) {
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  const auto typed = engine->QueryCandidatesEx(kSentence, "", kNow, nullptr, 0, false).candidates;
  EXPECT_EQ(Describe(QueryFirstSegment(*engine, kSentence, "")), Describe(typed));
  const auto lattice = LatticeCandidates(typed);
  ASSERT_FALSE(lattice.empty());
  EXPECT_EQ(lattice.front().surface, "今日はいい天気です");
}

TEST(EngineLattice, SafeModeConvertsWithoutTheModelAndGetsTheLattice) {
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  engine->RestoreHealthState(azookey::host::HealthState::SafeMode);
  azookey::host::ModelLoadOptions options;
  options.path = UniqueTempPath("azookey_engine_lattice_safe", ".gguf").string();
  // SafeMode refuses the load before reading the file, so the fallback converter stays active.
  ASSERT_FALSE(engine->LoadModelWithResult(options).ok);
  const auto lattice = LatticeCandidates(engine->QueryCandidates(kSentence, "", kNow));
  ASSERT_FALSE(lattice.empty());
  EXPECT_EQ(lattice.front().surface, "今日はいい天気です");
}

// Section 3.6: the degradations are logged by their result (and the layer) only, never with the
// reading or a surface, and a canceled request logs none.
TEST(EngineLattice, DegradationsAreLoggedWithoutTheReading) {
  const auto log_path = UniqueTempPath("azookey_engine_lattice_log", ".jsonl");
  std::string long_reading;
  for (int i = 0; i < 65; ++i) long_reading += "て";
  {
    azookey::logging::RuntimeLoggerOptions log_options;
    log_options.enabled = true;
    log_options.component = "host";
    log_options.output_path = log_path;
    azookey::logging::RuntimeLogger logger(log_options);
    // A layer whose CONN is in another id space is logged once, when it loads.
    const LatticeDirectory other_space("layer_space", "lattice_core");
    InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                           NoLimitConfig(), &logger);
    const auto results = engine.LoadBundledDictionaryLayers(other_space.Path());
    ASSERT_TRUE(results.back().loaded) << results.back().error;
    (void)engine.QueryCandidates(long_reading, "", kNow);  // rejected
    std::atomic<bool> cancel{true};
    EXPECT_TRUE(engine.QueryCandidates(kSentence, "", kNow, &cancel).empty());
    EXPECT_FALSE(LatticeCandidates(engine.QueryCandidates(kSentence, "", kNow)).empty());
  }
  std::ifstream stream(log_path);
  ASSERT_TRUE(stream.is_open());
  size_t connections = 0;
  std::vector<std::string> conversions;
  for (std::string line; std::getline(stream, line);) {
    const auto value = azookey::ipc::json::Parse(line);
    ASSERT_TRUE(value) << line;
    const auto event = value->GetString("event");
    if (!event || !event->starts_with("lattice_")) continue;
    EXPECT_EQ(line.find("て"), std::string::npos) << line;
    EXPECT_EQ(line.find("きょう"), std::string::npos) << line;
    std::set<std::string> fields;
    for (const auto& [key, field] : value->AsObject()) {
      (void)field;
      if (key != "ts" && key != "component" && key != "level" && key != "event") fields.insert(key);
    }
    if (*event == "lattice_connections") {
      ++connections;
      EXPECT_EQ(fields, (std::set<std::string>{"layer", "result"}));
      EXPECT_EQ(value->GetString("layer"), "sudachi_lexicon");
      EXPECT_EQ(value->GetString("result"), "unused");
    } else {
      EXPECT_EQ(*event, "lattice_conversion");
      EXPECT_EQ(fields, std::set<std::string>{"result"});
      conversions.push_back(value->GetString("result").value_or(""));
    }
  }
  stream.close();
  EXPECT_EQ(connections, 1U);
  // Only the over-long reading; the canceled and the complete requests log nothing.
  EXPECT_EQ(conversions, std::vector<std::string>{"rejected"});
  std::error_code ec;
  std::filesystem::remove(log_path, ec);
}

// M71-B (DEV-2137): an in-memory user dictionary of one word (never loaded or saved).
std::unique_ptr<azookey::learning::UserDictionary> UserDictionaryWith(
    const std::string& word, const std::string& ruby, std::optional<std::string> pos) {
  auto dictionary = std::make_unique<azookey::learning::UserDictionary>(
      UniqueTempPath("azookey_engine_lattice_user", ".json"));
  azookey::learning::UserWord user_word;
  user_word.word = word;
  user_word.ruby = ruby;
  user_word.pos = std::move(pos);
  dictionary->Add(user_word);
  return dictionary;
}

constexpr std::string_view kUserWordPathDebug = "lattice-user";

std::vector<Candidate> UserWordPaths(const std::vector<Candidate>& candidates) {
  std::vector<Candidate> paths;
  for (const auto& candidate : candidates)
    if (candidate.debug_info == kUserWordPathDebug) paths.push_back(candidate);
  return paths;
}

// user-dictionary-pos-spec section 5.1 on the lattice_user fixture: without the model, the forms
// of a registered verb are lattice nodes like the other words, so ぐぐった converts to ググった,
// and the user dictionary's list holds the registered form only (section 4.6).
TEST(EngineLattice, ARegisteredVerbConvertsConjugatedWithoutTheModel) {
  const auto with_pos = UserDictionaryWith("ググる", "ぐぐる", "verb_godan_ra");
  const auto without_pos = UserDictionaryWith("ググる", "ぐぐる", std::nullopt);
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice_user"));
  engine->SetUserDictionary(with_pos.get());
  const auto candidates = engine->QueryCandidates("ぐぐった", "", kNow);
  const auto lattice = LatticeCandidates(candidates);
  ASSERT_FALSE(lattice.empty());
  EXPECT_EQ(lattice.front().surface, "ググった");
  EXPECT_EQ(lattice.front().reading, "ぐぐった");
  EXPECT_EQ(lattice.front().debug_info, std::string(kLatticePrefix) + "1");
  // Section 5.1: no conjugated-word path of section 5.2 without the model.
  EXPECT_TRUE(UserWordPaths(candidates).empty());
  const auto page =
      engine->ListLearningEntries(azookey::host::LearningDataStore::UserDictionary, "", 0, 100);
  ASSERT_EQ(page.entries.size(), 1U);
  EXPECT_EQ(page.entries[0].surface, "ググる");
  // Without its part of speech, the word has no 連用形.
  engine->SetUserDictionary(without_pos.get());
  for (const auto& c : engine->QueryCandidates("ぐぐった", "", kNow))
    EXPECT_NE(c.surface, "ググった") << c.debug_info;
  engine->SetUserDictionary(nullptr);
}

// Section 3.5 (DEV-2365): the confirmed auto-words ぬこ (A), ぬ (B, C, D) and こてんき (x, y, z)
// give kTiedReading ten paths of one cost, A天気 and the nine of B to Dz, which go by their
// surface bytes (section 6.3), so the search alone would fill N = 8 with them. 転機 and テンキ
// over the span of 天気 cost 2500 and 6000 more and take the last two places.
const std::string kTiedReading = "ぬこてんき";

void ObserveTiedPaths(azookey::learning::AutoWordStore& auto_words) {
  ASSERT_TRUE(auto_words.Observe("A", "ぬこ", kNow, 1, true));
  for (const auto* surface : {"B", "C", "D"})
    ASSERT_TRUE(auto_words.Observe(surface, "ぬ", kNow, 1, true));
  for (const auto* surface : {"x", "y", "z"})
    ASSERT_TRUE(auto_words.Observe(surface, "こてんき", kNow, 1, true));
}

// The lattice candidates' surfaces and scores, in their order.
std::vector<std::pair<std::string, double>> Ranked(const std::vector<Candidate>& candidates) {
  std::vector<std::pair<std::string, double>> ranked;
  for (const auto& c : LatticeCandidates(candidates)) ranked.emplace_back(c.surface, c.score);
  return ranked;
}

const std::vector<std::pair<std::string, double>> kTiedRanked = {
    {"A天気", 1.0}, {"Bx", 1.0}, {"By", 1.0},     {"Bz", 1.0},
    {"Cx", 1.0},    {"Cy", 1.0}, {"A転機", 0.75}, {"Aテンキ", 0.4}};

TEST(EngineLattice, TheLastTwoPathsGoThroughAnotherWordOfTheFirstPath) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_NO_FATAL_FAILURE(ObserveTiedPaths(auto_words));
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path());
  engine->SetAutoWordStore(&auto_words);

  const auto candidates = engine->QueryCandidates(kTiedReading, "", kNow);
  EXPECT_EQ(Ranked(candidates), kTiedRanked) << ::testing::PrintToString(Describe(candidates));
  const auto lattice = LatticeCandidates(candidates);
  for (size_t i = 0; i < lattice.size(); ++i) {
    EXPECT_EQ(lattice[i].debug_info, std::string(kLatticePrefix) + std::to_string(i + 1));
    EXPECT_EQ(lattice[i].reading, kTiedReading);
  }
}

// Section 3.5: N below 8 takes no alternative paths. A learning store orders the window by
// score, so A転機 (0.75) would come before the converter's candidates had N = 7 taken it.
TEST(EngineLattice, FewerThanEightPathsTakeNoAlternativePaths) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_NO_FATAL_FAILURE(ObserveTiedPaths(auto_words));
  azookey::learning::LearningStore store(directory.Path() / "learning.tsv",
                                         &azookey::learning::test::Crypto());
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path(), true, &store);
  engine->SetAutoWordStore(&auto_words);
  const auto has_alternative = [](const std::vector<Candidate>& candidates) {
    return std::any_of(candidates.begin(), candidates.end(), [](const Candidate& c) {
      return c.surface == "A転機" || c.surface == "Aテンキ";
    });
  };

  const auto eight = engine->QueryCandidatesEx(kTiedReading, "", kNow, nullptr, 8).candidates;
  EXPECT_TRUE(has_alternative(eight)) << ::testing::PrintToString(Describe(eight));
  const auto seven = engine->QueryCandidatesEx(kTiedReading, "", kNow, nullptr, 7).candidates;
  EXPECT_FALSE(has_alternative(seven)) << ::testing::PrintToString(Describe(seven));
  const auto lattice = LatticeCandidates(seven);
  EXPECT_EQ(lattice.size(), 7U) << ::testing::PrintToString(Describe(seven));
  for (const auto& candidate : lattice) EXPECT_EQ(candidate.score, 1.0) << candidate.surface;
}

// Section 3.5: a first segment searched alone because its reading and the remaining one exceed
// 64 code points together takes no alternative paths, unlike the same reading without the
// remaining one.
TEST(EngineLattice, AFirstSegmentSearchedAloneTakesNoAlternativePaths) {
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_NO_FATAL_FAILURE(ObserveTiedPaths(auto_words));
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path());
  engine->SetAutoWordStore(&auto_words);

  const auto whole = QueryFirstSegment(*engine, kTiedReading, "");
  EXPECT_EQ(Ranked(whole), kTiedRanked) << ::testing::PrintToString(Describe(whole));
  std::string remaining;
  for (size_t i = 0; i < 60; ++i) remaining += "て";
  const auto alone = QueryFirstSegment(*engine, kTiedReading, remaining);
  const std::vector<std::pair<std::string, double>> searched = {
      {"A天気", 1.0}, {"Bx", 1.0}, {"By", 1.0}, {"Bz", 1.0},
      {"Cx", 1.0},    {"Cy", 1.0}, {"Cz", 1.0}, {"Dx", 1.0}};
  EXPECT_EQ(Ranked(alone), searched) << ::testing::PrintToString(Describe(alone));
  for (const auto& candidate : LatticeCandidates(alone))
    EXPECT_EQ(candidate.reading, kTiedReading) << candidate.surface;
}

#if !AZOOKEY_WITH_LLAMA_CPP
constexpr std::string_view kLatticeModelPrefix = "lattice-model;rank=";

std::vector<Candidate> LatticeModelCandidates(const std::vector<Candidate>& candidates) {
  std::vector<Candidate> paths;
  for (const auto& candidate : candidates)
    if (candidate.debug_info.starts_with(kLatticeModelPrefix)) paths.push_back(candidate);
  return paths;
}

// Section 3.2: a request the model converter fell back on gets the lattice; one it answered
// does not. The minimal GGUF loads only with the mock runtime (no real llama.cpp).
TEST(EngineLattice, ModelFallbacksGetTheLatticeAndAnsweredRequestsDoNot) {
  const auto model = UniqueTempPath("azookey_engine_lattice_model", ".gguf");
  {
    std::ofstream out(model, std::ios::binary);
    out.write("GGUF\x03\x00\x00\x00", 8);
  }
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  azookey::host::ModelLoadOptions options;
  options.path = model.string();
  options.mock_zenzai_candidates_for_tests = true;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  // The 15 ms budget of section 3.2 would let a slow build (coverage) cut the lattice off by
  // time; an hour leaves only the conditions under test. The budget itself is checked below.
  engine->SetLatticeFallbackBudgetForTests(std::chrono::hours(1));

  // The mock generates nothing for this reading: zenzai-degraded.
  const auto degraded = engine->QueryCandidates(kSentence, "", kNow);
  ASSERT_FALSE(degraded.empty());
  EXPECT_TRUE(std::any_of(degraded.begin(), degraded.end(), [](const Candidate& c) {
    return c.debug_info.find("zenzai-degraded") != std::string::npos;
  }));
  const auto lattice = LatticeCandidates(degraded);
  ASSERT_FALSE(lattice.empty());
  EXPECT_EQ(lattice.front().surface, "今日はいい天気です");

  // zenzai-deadline-fallback: the lattice's only path is the reading itself, which takes the
  // place of the fallback's identity candidate (score 1.0 over 0.6).
  const auto deadline = engine->QueryCandidates("じかんぎれ", "", kNow);
  EXPECT_TRUE(std::any_of(deadline.begin(), deadline.end(), [](const Candidate& c) {
    return c.debug_info.starts_with("lattice;rank=1") &&
           c.debug_info.find("zenzai-deadline-fallback") != std::string::npos;
  }));

  // The model answered: no lattice (stage 2 is off).
  const auto answered = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(answered.empty());
  EXPECT_EQ(answered.front().source, CandidateSource::Model);
  EXPECT_TRUE(LatticeCandidates(answered).empty());

  // A spent budget cuts the lattice off before its forward pass: no paths (section 6.4). The
  // deadline has passed before the search starts, so this does not depend on the machine's speed.
  engine->SetLatticeFallbackBudgetForTests(std::chrono::nanoseconds(0));
  const auto spent = engine->QueryCandidates(kSentence, "", kNow);
  ASSERT_FALSE(spent.empty());
  EXPECT_TRUE(LatticeCandidates(spent).empty());
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// DEV-2366 with a model: the model answers the typed reading (にほんご) and falls back on the other
// one (the mock generates nothing for きょうは: zenzai-degraded). With no model score for the
// other reading the two are not compared, and the other reading, neither being a word, gets its
// first stage 1 paths after the typed reading's candidates, as without a model.
TEST(EngineLattice, AnotherReadingTheModelFellBackOnGetsItsFirstPaths) {
  const auto model = UniqueTempPath("azookey_engine_lattice_other_reading", ".gguf");
  {
    std::ofstream out(model, std::ios::binary);
    out.write("GGUF\x03\x00\x00\x00", 8);
  }
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  azookey::host::ModelLoadOptions options;
  options.path = model.string();
  options.mock_zenzai_candidates_for_tests = true;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  engine->SetLatticeFallbackBudgetForTests(std::chrono::hours(1));

  const std::string typed_reading = "にほんご";
  const std::string other = "きょうは";
  const auto from_model = [](const Candidate& c) { return c.source == CandidateSource::Model; };
  const auto typed = engine->QueryCandidates(typed_reading, "", kNow);
  ASSERT_TRUE(std::any_of(typed.begin(), typed.end(), from_model))
      << ::testing::PrintToString(Describe(typed));
  const auto fell_back = engine->QueryCandidates(other, "", kNow);
  ASSERT_TRUE(std::none_of(fell_back.begin(), fell_back.end(), from_model));
  ASSERT_TRUE(std::any_of(fell_back.begin(), fell_back.end(), [](const Candidate& c) {
    return c.debug_info.find("zenzai-degraded") != std::string::npos;
  })) << ::testing::PrintToString(Describe(fell_back));
  const auto window = engine->QueryAmbiguousCandidatesEx(typed_reading, {other}, "", kNow, nullptr);
  EXPECT_TRUE(window.corrected_reading.empty());
  ASSERT_GE(window.candidates.size(), typed.size());
  for (size_t i = 0; i < typed.size(); ++i)
    EXPECT_EQ(window.candidates[i].surface, typed[i].surface) << i;
  const auto added = PathsOf(window.candidates, other);
  EXPECT_FALSE(added.empty()) << ::testing::PrintToString(Describe(window.candidates));
  EXPECT_LE(added.size(), InferenceEngine::kAmbiguousReadingLatticePaths);
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// M66 (segment-editing-spec section 5.3): a first segment the model fell back on gets the
// first segment's lattice candidates; one the model answered is converted as without the
// remaining reading.
TEST(EngineLattice, AFirstSegmentFollowsTheModelPathRules) {
  const auto model = UniqueTempPath("azookey_engine_lattice_first_segment", ".gguf");
  {
    std::ofstream out(model, std::ios::binary);
    out.write("GGUF\x03\x00\x00\x00", 8);
  }
  const auto engine = MakeEngine(NoLimitConfig(), Fixture("lattice"));
  azookey::host::ModelLoadOptions options;
  options.path = model.string();
  options.mock_zenzai_candidates_for_tests = true;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  engine->SetLatticeFallbackBudgetForTests(std::chrono::hours(1));

  // The mock generates nothing for おきょう: zenzai-degraded, and the lattice of section 5.3.
  const auto degraded = QueryFirstSegment(*engine, "おきょう", "はいいてんきです");
  EXPECT_TRUE(std::any_of(degraded.begin(), degraded.end(), [](const Candidate& c) {
    return c.debug_info.find("zenzai-degraded") != std::string::npos;
  }));
  const auto lattice = LatticeCandidates(degraded);
  ASSERT_GE(lattice.size(), 2U);
  EXPECT_EQ(lattice[0].surface, "お今日");
  EXPECT_EQ(lattice[0].reading, "おきょう");
  EXPECT_EQ(lattice[1].surface, "お京");
  EXPECT_DOUBLE_EQ(lattice[1].score, 0.6);

  // The model answered: no lattice, and the remaining reading changes nothing.
  const auto answered = QueryFirstSegment(*engine, "にほんご", "です");
  ASSERT_FALSE(answered.empty());
  EXPECT_EQ(answered.front().source, CandidateSource::Model);
  EXPECT_TRUE(LatticeCandidates(answered).empty());
  EXPECT_EQ(Describe(answered), Describe(QueryFirstSegment(*engine, "にほんご", "")));
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// An engine over the lattice_user fixture with the mock model loaded (it answers にほんご and
// じゅうふく, and falls back on the other readings), and the 15 ms of section 5.2 lifted so a
// slow build does not cut the path off by time.
std::unique_ptr<InferenceEngine> MakeModelEngine(const EngineConfig& config,
                                                 const std::filesystem::path& model,
                                                 bool expect_lattice = true) {
  {
    std::ofstream out(model, std::ios::binary);
    out.write("GGUF\x03\x00\x00\x00", 8);
  }
  auto engine = MakeEngine(config, Fixture("lattice_user"), expect_lattice);
  azookey::host::ModelLoadOptions options;
  options.path = model.string();
  options.mock_zenzai_candidates_for_tests = true;
  EXPECT_TRUE(engine->LoadModelWithResult(options).ok);
  engine->SetLatticeFallbackBudgetForTests(std::chrono::hours(1));
  return engine;
}

// Section 3.5 (DEV-2365) on a request the model fell back on (the mock generates nothing for
// kTiedReading): the same last two paths as without the model.
TEST(EngineLattice, AFallenBackRequestsLastTwoPathsGoThroughAnotherWord) {
  const auto model = UniqueTempPath("azookey_engine_lattice_alternatives", ".gguf");
  {
    std::ofstream out(model, std::ios::binary);
    out.write("GGUF\x03\x00\x00\x00", 8);
  }
  const LatticeDirectory directory("sudachi_lexicon", "lattice_core");
  azookey::learning::AutoWordStore auto_words(directory.Path() / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  ASSERT_NO_FATAL_FAILURE(ObserveTiedPaths(auto_words));
  const auto engine = MakeEngine(NoLimitConfig(), directory.Path());
  azookey::host::ModelLoadOptions options;
  options.path = model.string();
  options.mock_zenzai_candidates_for_tests = true;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  engine->SetLatticeFallbackBudgetForTests(std::chrono::hours(1));
  engine->SetAutoWordStore(&auto_words);

  const auto candidates = engine->QueryCandidates(kTiedReading, "", kNow);
  EXPECT_TRUE(std::any_of(candidates.begin(), candidates.end(), [](const Candidate& c) {
    return c.debug_info.find("zenzai-degraded") != std::string::npos;
  })) << ::testing::PrintToString(Describe(candidates));
  EXPECT_EQ(Ranked(candidates), kTiedRanked) << ::testing::PrintToString(Describe(candidates));
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

TEST(EngineLattice, DegradedModelFallbackIncludesConfirmedAutoWordNodes) {
  const auto model = UniqueTempPath("azookey_engine_lattice_auto_word_fallback", ".gguf");
  azookey::learning::AutoWordStore auto_words(model.parent_path() / model.stem(),
                                              &azookey::learning::test::Crypto());
  ASSERT_TRUE(auto_words.Observe("古美", "こみ", kNow, 1, true));
  const auto engine = MakeModelEngine(NoLimitConfig(), model);
  engine->SetAutoWordStore(&auto_words);

  const auto candidates = engine->QueryCandidates("ぬこみ", "", kNow);
  EXPECT_TRUE(std::any_of(candidates.begin(), candidates.end(), [](const Candidate& c) {
    return c.debug_info.find("zenzai-degraded") != std::string::npos;
  }));
  const auto lattice = LatticeCandidates(candidates);
  EXPECT_TRUE(std::any_of(lattice.begin(), lattice.end(),
                          [](const Candidate& c) { return c.surface == "ぬ古美"; }));
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

TEST(EngineLattice, ConfirmedAutoWordContributesToTheUserWordPathThreshold) {
  const auto model = UniqueTempPath("azookey_engine_lattice_auto_word_threshold", ".gguf");
  azookey::learning::AutoWordStore auto_words(model.parent_path() / model.stem(),
                                              &azookey::learning::test::Crypto());
  const auto dictionary = UserDictionaryWith("ニホむ", "にほむ", "verb_godan_ma");
  const auto engine = MakeModelEngine(NoLimitConfig(), model);
  engine->SetUserDictionary(dictionary.get());
  engine->SetAutoWordStore(&auto_words);
  // Remove the fixture's 日本 and 語. The conjugated form can use an unknown ご and is the best
  // path when there is no auto-word. A single auto-word then beats it by more than T.
  engine->EnableDictionaryLayer(azookey::learning::LayerId::Sudachi, false);
  const auto before = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(before.empty());
  EXPECT_EQ(before.front().source, CandidateSource::Model);
  const auto paths = UserWordPaths(before);
  ASSERT_EQ(paths.size(), 1U);
  EXPECT_EQ(paths.front().surface, "ニホんご");

  ASSERT_TRUE(auto_words.Observe("日本語候補", "にほんご", kNow, 1, true));
  EXPECT_TRUE(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).empty());
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// M71-B (DEV-2137, user-dictionary-pos-spec sections 5.2 and 5.3): a request the model answered
// gets one path through a conjugated user dictionary word, just below the model's first
// candidate. On the fixture, にほんご costs 4000 as 日本|語 and 14000 through にほん, the
// 撥音便 of ニホむ: T (10000) above, so it is added.
TEST(EngineLattice, AModelAnsweredRequestGetsThePathThroughAConjugatedUserWord) {
  const auto model = UniqueTempPath("azookey_engine_lattice_user_path", ".gguf");
  const auto dictionary = UserDictionaryWith("ニホむ", "にほむ", "verb_godan_ma");
  const auto engine = MakeModelEngine(NoLimitConfig(), model);
  engine->SetUserDictionary(dictionary.get());

  const auto answered = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(answered.empty());
  EXPECT_EQ(answered.front().source, CandidateSource::Model);
  double model_best = 0;
  for (const auto& c : answered)
    if (c.source == CandidateSource::Model) model_best = (std::max)(model_best, c.score);
  const auto paths = UserWordPaths(answered);
  ASSERT_EQ(paths.size(), 1U) << ::testing::PrintToString(Describe(answered));
  EXPECT_EQ(paths[0].surface, "ニホん語");
  EXPECT_EQ(paths[0].reading, "にほんご");
  EXPECT_EQ(paths[0].source, CandidateSource::SystemDictionary);
  EXPECT_DOUBLE_EQ(paths[0].score, (std::max)(0.1, model_best - 0.01));
  // Stage 2 stays off: no N-best of the lattice beside it.
  EXPECT_TRUE(LatticeCandidates(answered).empty());

  // Live conversion (and reconversion, sent as live) gets none.
  EXPECT_TRUE(
      UserWordPaths(engine->QueryCandidatesEx("にほんご", "", kNow, nullptr, 0, true).candidates)
          .empty());
  // A reading no form matches gets none: the model answers じゅうふく too.
  const auto unrelated = engine->QueryCandidates("じゅうふく", "", kNow);
  ASSERT_FALSE(unrelated.empty());
  EXPECT_EQ(unrelated.front().source, CandidateSource::Model);
  EXPECT_TRUE(UserWordPaths(unrelated).empty());
  // A first segment's request is searched as its own reading (segment-editing-spec 5.3).
  const auto first = QueryFirstSegment(*engine, "にほんご", "です");
  const auto first_paths = UserWordPaths(first);
  ASSERT_EQ(first_paths.size(), 1U);
  EXPECT_EQ(first_paths[0].surface, "ニホん語");
  EXPECT_EQ(first_paths[0].reading, "にほんご");
  // A request the model fell back on gets the lattice of section 3.2 instead.
  const auto fallen = engine->QueryCandidates("にほんごです", "", kNow);
  EXPECT_FALSE(LatticeCandidates(fallen).empty());
  EXPECT_TRUE(UserWordPaths(fallen).empty());
  // The user dictionary switched off.
  engine->EnableDictionaryLayer(azookey::learning::LayerId::User, false);
  EXPECT_TRUE(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).empty());
  engine->EnableDictionaryLayer(azookey::learning::LayerId::User, true);
  EXPECT_EQ(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).size(), 1U);
  // A spent budget stops the search before its forward pass (section 5.4).
  engine->SetLatticeFallbackBudgetForTests(std::chrono::nanoseconds(0));
  EXPECT_TRUE(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).empty());
  // A canceled request returns nothing at all.
  engine->SetLatticeFallbackBudgetForTests(std::chrono::hours(1));
  std::atomic<bool> cancel{true};
  EXPECT_TRUE(engine->QueryCandidates("にほんご", "", kNow, &cancel).empty());
  engine->SetUserDictionary(nullptr);
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// Section 5.2's threshold: through にほん of ニホぬ the path costs one more than through ニホむ
// (the fixture's one costly connection), 10001 above the best path, so it is not added; and
// without lattice_core, or with a noun of the same reading, there is no path.
TEST(EngineLattice, TheConjugatedUserWordPathStaysWithinTOfTheBestPath) {
  const auto model = UniqueTempPath("azookey_engine_lattice_user_threshold", ".gguf");
  const auto over = UserDictionaryWith("ニホぬ", "にほぬ", "verb_godan_na");
  const auto noun = UserDictionaryWith("ニホん", "にほん", std::nullopt);
  const auto at = UserDictionaryWith("ニホむ", "にほむ", "verb_godan_ma");
  const auto engine = MakeModelEngine(NoLimitConfig(), model);
  engine->SetUserDictionary(over.get());
  const auto above = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(above.empty());
  EXPECT_EQ(above.front().source, CandidateSource::Model);
  EXPECT_TRUE(UserWordPaths(above).empty());
  engine->SetUserDictionary(noun.get());
  EXPECT_TRUE(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).empty());
  engine->SetUserDictionary(at.get());
  EXPECT_EQ(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).size(), 1U);
  engine->SetUserDictionary(nullptr);
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// Stage 2 (lattice-conversion-spec section 3.3, DEV-2102) on the lattice_user fixture: a request
// the model answered and NLL scores gets the lattice's paths below the model's best candidate, as
// new surfaces, and keeps only the ones NLL scored. The stand-in for NLL scores the system
// dictionary candidates whose surface `scored` accepts, or fails (budget_exceeded) without a tag.
TEST(EngineLattice, StageTwoKeepsTheLatticePathsNllScoredBelowTheModel) {
  const auto model = UniqueTempPath("azookey_engine_lattice_stage_two", ".gguf");
  auto config = NoLimitConfig();
  config.nll.enabled = true;
  const auto engine = MakeModelEngine(config, model);
  std::vector<Candidate> seen;
  bool fail = false;
  std::function<bool(const Candidate&)> scored = [](const Candidate&) { return true; };
  engine->SetNllRerankForTests([&](std::vector<Candidate>& candidates) {
    seen = candidates;
    azookey::host::NllOutcome outcome;
    if (fail) {
      outcome.reason = "budget_exceeded";
      return outcome;
    }
    for (auto& candidate : candidates)
      if (candidate.source == CandidateSource::SystemDictionary && scored(candidate)) {
        candidate.debug_info += candidate.debug_info.empty() ? "" : ";";
        candidate.debug_info += "nll=1.000000;nlld=0.000000";
        ++outcome.applied;
      }
    outcome.targets = outcome.applied;
    outcome.reason = outcome.applied ? "applied" : "no_target";
    return outcome;
  });
  const auto model_scores = [](const std::vector<Candidate>& candidates) {
    std::vector<double> scores;
    for (const auto& c : candidates)
      if (c.source == CandidateSource::Model) scores.push_back(c.score);
    return scores;
  };

  // Stage 2 off: the candidates the rest of the test compares against.
  fail = true;
  const auto off = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(off.empty());
  EXPECT_EQ(off.front().source, CandidateSource::Model);
  EXPECT_TRUE(LatticeModelCandidates(seen).empty());
  const auto scores = model_scores(off);
  ASSERT_FALSE(scores.empty());
  const double model_best = *std::max_element(scores.begin(), scores.end());
  const double model_lowest = *std::min_element(scores.begin(), scores.end());

  config.lattice.with_model = true;
  config.lattice.with_model_paths = 4;
  engine->ApplyConfig(config);
  // NLL failed: its candidates had the paths, and the result is as with stage 2 off.
  const auto failed = engine->QueryCandidates("にほんご", "", kNow);
  const auto offered = LatticeModelCandidates(seen);
  ASSERT_FALSE(offered.empty()) << ::testing::PrintToString(Describe(seen));
  ASSERT_LE(offered.size(), 4U);
  EXPECT_EQ(Describe(failed), Describe(off));

  // NLL scored them: they stay, ranked below the model's best (and below the slot of the
  // conjugated user word path), as system dictionary candidates of new surfaces.
  fail = false;
  const auto applied = engine->QueryCandidates("にほんご", "", kNow);
  const auto kept = LatticeModelCandidates(applied);
  ASSERT_EQ(kept.size(), offered.size()) << ::testing::PrintToString(Describe(applied));
  std::set<std::string> other_surfaces;
  for (const auto& c : off) other_surfaces.insert(c.surface);
  for (size_t i = 0; i < kept.size(); ++i) {
    EXPECT_EQ(kept[i].source, CandidateSource::SystemDictionary);
    EXPECT_EQ(kept[i].reading, "にほんご");
    EXPECT_FALSE(other_surfaces.contains(kept[i].surface)) << kept[i].surface;
    const auto rank = std::stoul(kept[i].debug_info.substr(kLatticeModelPrefix.size()));
    EXPECT_DOUBLE_EQ(kept[i].score, (std::max)(0.1, model_best - 0.01 - 0.01 * rank));
    EXPECT_LT(kept[i].score, model_best);
  }
  EXPECT_EQ(applied.front().source, CandidateSource::Model);

  // Only the paths NLL scored stay. The lattice's first path here is 日本語, the model's surface,
  // so the first path offered has a later rank.
  const std::string first_offered = offered.front().debug_info;
  scored = [&](const Candidate& c) { return c.debug_info == first_offered; };
  const auto first_query = engine->QueryCandidates("にほんご", "", kNow);
  const auto first_only = LatticeModelCandidates(first_query);
  ASSERT_EQ(first_only.size(), 1U) << ::testing::PrintToString(Describe(first_query));
  EXPECT_TRUE(first_only.front().debug_info.starts_with(first_offered + ";nll="));
  scored = [](const Candidate&) { return true; };

  // The other band starts below the model's lowest candidate; k limits the paths, the model's
  // surface among them (path 1, 日本語) too.
  config.lattice.with_model_band = azookey::host::LatticeModelBand::BelowModelLowest;
  config.lattice.with_model_paths = 2;
  engine->ApplyConfig(config);
  const auto lowest = LatticeModelCandidates(engine->QueryCandidates("にほんご", "", kNow));
  ASSERT_EQ(lowest.size(), 1U);
  EXPECT_TRUE(lowest.front().debug_info.starts_with(std::string(kLatticeModelPrefix) + "2;"));
  EXPECT_DOUBLE_EQ(lowest.front().score, (std::max)(0.1, model_lowest - 0.02));

  // Without NLL, live, or stage 2 off, stage 2 adds nothing and NLL is not asked.
  seen.clear();
  auto without_nll = config;
  without_nll.nll.enabled = false;
  engine->ApplyConfig(without_nll);
  const auto plain = engine->QueryCandidates("にほんご", "", kNow);
  EXPECT_TRUE(LatticeModelCandidates(plain).empty());
  EXPECT_TRUE(seen.empty());
  auto stage_two_off = without_nll;
  stage_two_off.lattice.with_model = false;
  engine->ApplyConfig(stage_two_off);
  EXPECT_EQ(Describe(engine->QueryCandidates("にほんご", "", kNow)), Describe(plain));
  engine->ApplyConfig(config);
  EXPECT_TRUE(LatticeModelCandidates(
                  engine->QueryCandidatesEx("にほんご", "", kNow, nullptr, 0, true).candidates)
                  .empty());
  EXPECT_TRUE(seen.empty());  // A live request runs no NLL rerank.
  // A request the model fell back on gets stage 1's lattice only.
  const auto fallen = engine->QueryCandidates("にほんごです", "", kNow);
  EXPECT_FALSE(LatticeCandidates(fallen).empty());
  EXPECT_TRUE(LatticeModelCandidates(fallen).empty());
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// Section 5.4: without lattice_core (the lattice off at load leaves it unloaded), no path.
TEST(EngineLattice, NoConjugatedUserWordPathWithoutLatticeCore) {
  const auto model = UniqueTempPath("azookey_engine_lattice_user_no_core", ".gguf");
  const auto dictionary = UserDictionaryWith("ニホむ", "にほむ", "verb_godan_ma");
  const auto engine = MakeModelEngine(NoLimitConfig(false), model);
  engine->SetUserDictionary(dictionary.get());
  const auto plain = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(plain.empty());
  EXPECT_EQ(plain.front().source, CandidateSource::Model);
  EXPECT_TRUE(UserWordPaths(plain).empty());
  engine->SetUserDictionary(nullptr);
  std::error_code ec;
  std::filesystem::remove(model, ec);
}

// The lattice switched off after lattice_core loaded counts as no lattice_core: the path stops
// with stage 1, and comes back when the lattice is switched on again.
TEST(EngineLattice, NoConjugatedUserWordPathWithTheLatticeSwitchedOff) {
  const auto model = UniqueTempPath("azookey_engine_lattice_user_switched_off", ".gguf");
  const auto dictionary = UserDictionaryWith("ニホむ", "にほむ", "verb_godan_ma");
  const auto engine = MakeModelEngine(NoLimitConfig(), model);
  engine->SetUserDictionary(dictionary.get());
  // Precondition: with the lattice on, the path is added.
  ASSERT_EQ(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).size(), 1U);
  engine->ApplyConfig(NoLimitConfig(false));
  const auto off = engine->QueryCandidates("にほんご", "", kNow);
  ASSERT_FALSE(off.empty());
  EXPECT_EQ(off.front().source, CandidateSource::Model);
  EXPECT_TRUE(UserWordPaths(off).empty());
  // Stage 1 stops too: a request the model fell back on gets no lattice.
  EXPECT_TRUE(LatticeCandidates(engine->QueryCandidates("にほんごです", "", kNow)).empty());
  engine->ApplyConfig(NoLimitConfig());
  EXPECT_EQ(UserWordPaths(engine->QueryCandidates("にほんご", "", kNow)).size(), 1U);
  engine->SetUserDictionary(nullptr);
  std::error_code ec;
  std::filesystem::remove(model, ec);
}
#endif

}  // namespace
}  // namespace engine_lattice_test
