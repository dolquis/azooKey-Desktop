// Lattice building and search on in-memory vocabularies and matrices
// (docs/lattice-conversion-spec.md sections 4 to 7 and 11).
#include "azookey/core/Lattice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "azookey/core/LatticeConnection.h"
#include "azookey/core/LatticeSearch.h"

namespace {
using namespace azookey::core;

// A CMAT section whose ids 0..count-1 all have indices equal to the id.
class TestMatrix {
 public:
  TestMatrix(uint32_t count, const std::function<int16_t(uint32_t, uint32_t)>& cost) {
    const auto u16 = [&](uint32_t value) {
      bytes_.push_back(static_cast<char>(value & 0xff));
      bytes_.push_back(static_cast<char>((value >> 8) & 0xff));
    };
    const auto u32 = [&](uint32_t value) {
      u16(value & 0xffff);
      u16(value >> 16);
    };
    for (const auto value : {count, count, count, count, 0U, 0U}) u32(value);
    for (int table = 0; table < 2; ++table)
      for (uint32_t id = 0; id < count; ++id) u16(id);
    while (bytes_.size() % 8) bytes_.push_back('\0');
    for (uint32_t right = 0; right < count; ++right)
      for (uint32_t left = 0; left < count; ++left) u16(static_cast<uint16_t>(cost(right, left)));
    std::string error;
    parsed_ = matrix_.Parse(bytes_, error);
  }
  TestMatrix(const TestMatrix&) = delete;
  TestMatrix& operator=(const TestMatrix&) = delete;
  bool Parsed() const { return parsed_; }
  const ConnectionMatrix& Matrix() const { return matrix_; }

 private:
  std::string bytes_;
  ConnectionMatrix matrix_;
  bool parsed_{};
};

struct Word {
  std::string reading;
  std::string surface;
  uint16_t left_id{};
  uint16_t right_id{};
  int16_t cost{};
  LatticeWordClass word_class{LatticeWordClass::Independent};
  LatticeScript script{LatticeScript::Other};
  uint16_t pos{kNoLatticePos};
  bool marked{};
};

class WordVocabulary : public ILatticeVocabulary {
 public:
  explicit WordVocabulary(std::vector<Word> words) : words_(std::move(words)) {}
  bool CommonPrefix(std::string_view key, std::vector<LatticeEntry>& out) const override {
    if (fail_) return false;
    for (const auto& word : words_) {
      if (key.substr(0, word.reading.size()) != word.reading) continue;
      out.push_back({static_cast<uint32_t>(word.reading.size()), word.surface, word.left_id,
                     word.right_id, word.cost, word.pos, word.word_class, word.script,
                     word.marked});
    }
    return true;
  }
  void Fail() { fail_ = true; }

 private:
  std::vector<Word> words_;
  bool fail_{};
};

LatticePenalties NoPenalties() { return {0, 0, 0, 0}; }

LatticeParameters Parameters(const TestMatrix& matrix, LatticePenalties penalties) {
  return {&matrix.Matrix(), penalties, 1, 1};
}

// Everything the tests compare about a path.
struct Summary {
  int32_t cost{};
  std::string surface;
  std::vector<uint32_t> segment_bounds;
  bool operator==(const Summary&) const = default;
};

std::ostream& operator<<(std::ostream& out, const Summary& summary) {
  out << summary.cost << " " << summary.surface << " [";
  for (const auto bound : summary.segment_bounds) out << bound << " ";
  return out << "]";
}

Summary Summarize(const LatticePath& path) {
  Summary summary{path.cost, path.Surface(), {}};
  for (size_t i = 1; i < path.segments.size(); ++i)
    summary.segment_bounds.push_back(path.segments[i].begin);
  return summary;
}

std::vector<Summary> Summaries(const LatticeResult& result) {
  std::vector<Summary> summaries;
  for (const auto& path : result.paths) summaries.push_back(Summarize(path));
  return summaries;
}

bool IsBoundary(LatticeWordClass previous, LatticeWordClass next) {
  if (next == LatticeWordClass::Function || previous == LatticeWordClass::Prefix) return false;
  return !(previous == LatticeWordClass::Unknown && next == LatticeWordClass::Unknown);
}

// Every BOS-to-EOS path, with the constraints of spec section 7.3 applied literally, ordered
// as spec section 6.3 orders them and folded by surface.
struct Exhaustive {
  std::vector<Summary> ranked;
  size_t paths{};
};

Exhaustive Enumerate(const Lattice& lattice, const ConnectionMatrix& matrix,
                     const LatticeConstraints& constraints = {}) {
  struct Full {
    Summary summary;
    std::vector<uint32_t> word_bounds;
    std::vector<std::tuple<uint16_t, uint16_t, uint16_t>> ids;
  };
  std::vector<Full> all;
  const auto& nodes = lattice.Nodes();
  const std::set<uint32_t> breaks(constraints.segment_breaks.begin(),
                                  constraints.segment_breaks.end());
  const std::set<uint32_t> joins(constraints.segment_joins.begin(),
                                 constraints.segment_joins.end());
  std::vector<uint32_t> path;
  std::function<void(uint32_t)> walk = [&](uint32_t position) {
    if (position == lattice.Length()) {
      Full full;
      int32_t cost = 0;
      uint16_t right = matrix.RightIndex(0);
      for (size_t i = 0; i < path.size(); ++i) {
        const auto& node = nodes[path[i]];
        cost += matrix.Cost(right, node.left_index) + node.cost;
        right = node.right_index;
        full.summary.surface.append(node.surface);
        full.ids.emplace_back(node.left_id, node.right_id, node.pos);
        if (i == 0) continue;
        const bool boundary = IsBoundary(nodes[path[i - 1]].word_class, node.word_class);
        full.word_bounds.push_back(node.begin);
        if (boundary) full.summary.segment_bounds.push_back(node.begin);
        if ((breaks.count(node.begin) && !boundary) || (joins.count(node.begin) && boundary))
          return;
      }
      for (const auto* positions : {&constraints.segment_breaks, &constraints.word_boundaries})
        for (const auto required : *positions)
          if (std::find(full.word_bounds.begin(), full.word_bounds.end(), required) ==
              full.word_bounds.end())
            return;
      full.summary.cost = cost + matrix.Cost(right, matrix.LeftIndex(0));
      all.push_back(std::move(full));
      return;
    }
    for (const auto index : lattice.BeginningAt(position)) {
      path.push_back(index);
      walk(nodes[index].end);
      path.pop_back();
    }
  };
  walk(0);
  std::sort(all.begin(), all.end(), [](const Full& a, const Full& b) {
    return std::tie(a.summary.cost, a.summary.surface, a.summary.segment_bounds, a.word_bounds,
                    a.ids) < std::tie(b.summary.cost, b.summary.surface, b.summary.segment_bounds,
                                      b.word_bounds, b.ids);
  });
  Exhaustive result;
  result.paths = all.size();
  std::set<std::string> seen;
  for (const auto& full : all)
    if (seen.insert(full.summary.surface).second) result.ranked.push_back(full.summary);
  return result;
}

// Spec section 11 (M66) literally: every BOS-to-EOS path with a word boundary at `head_end`,
// costed in full without B(r), ranked by the section 6.3 order of its head [0, head_end) and
// folded by the head's surface, so each head surface keeps its smallest full cost.
std::vector<Summary> EnumerateHeads(const Lattice& lattice, const ConnectionMatrix& matrix,
                                    uint32_t head_end) {
  struct Head {
    Summary summary;
    std::vector<uint32_t> word_bounds;
    std::vector<std::tuple<uint16_t, uint16_t, uint16_t>> ids;
  };
  std::vector<Head> all;
  const auto& nodes = lattice.Nodes();
  std::vector<uint32_t> path;
  std::function<void(uint32_t)> walk = [&](uint32_t position) {
    if (position == lattice.Length()) {
      Head head;
      int32_t cost = 0;
      uint16_t right = matrix.RightIndex(0);
      bool crossed = true;
      for (size_t i = 0; i < path.size(); ++i) {
        const auto& node = nodes[path[i]];
        cost += matrix.Cost(right, node.left_index) + node.cost;
        right = node.right_index;
        if (node.begin == head_end) crossed = false;
        if (node.end > head_end) continue;
        head.summary.surface.append(node.surface);
        head.ids.emplace_back(node.left_id, node.right_id, node.pos);
        if (i == 0) continue;
        head.word_bounds.push_back(node.begin);
        if (IsBoundary(nodes[path[i - 1]].word_class, node.word_class))
          head.summary.segment_bounds.push_back(node.begin);
      }
      if (crossed) return;  // A word spans head_end.
      head.summary.cost = cost + matrix.Cost(right, matrix.LeftIndex(0));
      all.push_back(std::move(head));
      return;
    }
    for (const auto index : lattice.BeginningAt(position)) {
      path.push_back(index);
      walk(nodes[index].end);
      path.pop_back();
    }
  };
  walk(0);
  std::sort(all.begin(), all.end(), [](const Head& a, const Head& b) {
    return std::tie(a.summary.cost, a.summary.surface, a.summary.segment_bounds, a.word_bounds,
                    a.ids) < std::tie(b.summary.cost, b.summary.surface, b.summary.segment_bounds,
                                      b.word_bounds, b.ids);
  });
  std::vector<Summary> ranked;
  std::set<std::string> seen;
  for (const auto& head : all)
    if (seen.insert(head.summary.surface).second) ranked.push_back(head.summary);
  return ranked;
}

// xorshift32: the same sequence on every standard library.
class Random {
 public:
  explicit Random(uint32_t seed) : state_(seed ? seed : 1) {}
  uint32_t Next(uint32_t bound) {
    state_ ^= state_ << 13;
    state_ ^= state_ >> 17;
    state_ ^= state_ << 5;
    return state_ % bound;
  }

 private:
  uint32_t state_;
};

constexpr const char* kKana[] = {"あ", "い", "う"};
constexpr const char* kSurfaces[] = {"甲", "乙", "丙", "丁", "甲乙"};
constexpr LatticeWordClass kClasses[] = {LatticeWordClass::Independent, LatticeWordClass::Function,
                                         LatticeWordClass::Prefix};

std::string RandomKana(Random& random, uint32_t length) {
  std::string text;
  for (uint32_t i = 0; i < length; ++i) text += kKana[random.Next(3)];
  return text;
}

std::vector<Word> RandomWords(Random& random) {
  std::vector<Word> words;
  const auto count = 6 + random.Next(6);
  for (uint32_t i = 0; i < count; ++i) {
    Word word;
    word.reading = RandomKana(random, 1 + random.Next(3));
    word.surface = kSurfaces[random.Next(5)];
    word.left_id = static_cast<uint16_t>(1 + random.Next(5));
    word.right_id = static_cast<uint16_t>(1 + random.Next(5));
    word.cost = static_cast<int16_t>(random.Next(4) * 500);
    word.word_class = kClasses[random.Next(3)];
    words.push_back(word);
  }
  return words;
}

std::unique_ptr<TestMatrix> RandomMatrix(Random& random) {
  std::vector<int16_t> costs(36);
  for (auto& cost : costs) cost = static_cast<int16_t>(random.Next(5) * 250);
  return std::make_unique<TestMatrix>(
      6, [costs](uint32_t right, uint32_t left) { return costs[right * 6 + left]; });
}

LatticeResult Search(const Lattice& lattice, const TestMatrix& matrix, size_t max_paths,
                     LatticeConstraints constraints = {}) {
  LatticeQuery query;
  query.max_paths = max_paths;
  query.constraints = std::move(constraints);
  EXPECT_EQ(lattice.Matrix(), &matrix.Matrix());
  return SearchLattice(lattice, query);
}

TEST(LatticeSearch, BestAndNBestMatchExhaustiveEnumeration) {
  size_t compared = 0;
  for (uint32_t seed = 1; seed <= 120; ++seed) {
    Random random(seed);
    const auto matrix = RandomMatrix(random);
    ASSERT_TRUE(matrix->Parsed());
    WordVocabulary vocabulary(RandomWords(random));
    const ILatticeVocabulary* vocabularies[] = {&vocabulary};
    const auto reading = RandomKana(random, 2 + random.Next(4));
    // Small penalties keep unknown-word nodes in the running.
    Lattice lattice;
    ASSERT_EQ(
        BuildLattice(reading, Parameters(*matrix, {0, 0, 100, 900}), vocabularies, {}, lattice)
            .status,
        LatticeStatus::Complete);
    const auto expected = Enumerate(lattice, matrix->Matrix());
    ASSERT_FALSE(expected.ranked.empty());
    const auto best = Search(lattice, *matrix, 1);
    ASSERT_EQ(best.status, LatticeStatus::Complete);
    ASSERT_EQ(best.paths.size(), 1U);
    EXPECT_EQ(best.paths[0].cost, expected.ranked[0].cost) << "seed " << seed;
    const auto nbest = Search(lattice, *matrix, 5);
    if (nbest.limited) continue;
    ++compared;
    const std::vector<Summary> top(
        expected.ranked.begin(),
        expected.ranked.begin() + std::min<size_t>(5, expected.ranked.size()));
    EXPECT_EQ(Summaries(nbest), top) << "seed " << seed;
  }
  EXPECT_GE(compared, 100U);
}

TEST(LatticeSearch, ConstraintsMatchExhaustiveEnumeration) {
  size_t compared = 0;
  for (uint32_t seed = 1; seed <= 120; ++seed) {
    Random random(seed * 7919);
    const auto matrix = RandomMatrix(random);
    WordVocabulary vocabulary(RandomWords(random));
    const ILatticeVocabulary* vocabularies[] = {&vocabulary};
    const auto length = 3 + random.Next(3);
    const auto reading = RandomKana(random, length);
    Lattice lattice;
    ASSERT_EQ(
        BuildLattice(reading, Parameters(*matrix, {0, 0, 100, 900}), vocabularies, {}, lattice)
            .status,
        LatticeStatus::Complete);
    LatticeConstraints constraints;
    const auto first = 1 + random.Next(length - 1);
    const auto second = 1 + random.Next(length - 1);
    constraints.segment_breaks.push_back(first);
    if (second != first) constraints.segment_joins.push_back(second);
    const auto expected = Enumerate(lattice, matrix->Matrix(), constraints);
    const auto result = Search(lattice, *matrix, 4, constraints);
    ASSERT_EQ(result.status, LatticeStatus::Complete);
    if (result.limited) continue;
    ++compared;
    const std::vector<Summary> top(
        expected.ranked.begin(),
        expected.ranked.begin() + std::min<size_t>(4, expected.ranked.size()));
    EXPECT_EQ(Summaries(result), top) << "seed " << seed;
    for (const auto& path : result.paths) {
      std::vector<uint32_t> bounds;
      for (size_t i = 1; i < path.segments.size(); ++i) bounds.push_back(path.segments[i].begin);
      EXPECT_NE(std::find(bounds.begin(), bounds.end(), first), bounds.end()) << "seed " << seed;
      if (second != first)
        EXPECT_EQ(std::find(bounds.begin(), bounds.end(), second), bounds.end()) << "seed " << seed;
    }
  }
  EXPECT_GE(compared, 100U);
}

// M66 (spec sections 7.3 and 11): a word boundary drops the paths without one there, and the
// head candidates of one word boundary p are the full enumeration's smallest cost per head
// surface, in cost order.
TEST(LatticeSearch, WordBoundaryAndHeadCandidatesMatchExhaustiveEnumeration) {
  size_t compared = 0;
  for (uint32_t seed = 1; seed <= 120; ++seed) {
    Random random(seed * 104729);
    const auto matrix = RandomMatrix(random);
    WordVocabulary vocabulary(RandomWords(random));
    const ILatticeVocabulary* vocabularies[] = {&vocabulary};
    const auto length = 3 + random.Next(4);
    const auto reading = RandomKana(random, length);
    Lattice lattice;
    ASSERT_EQ(
        BuildLattice(reading, Parameters(*matrix, {0, 0, 100, 900}), vocabularies, {}, lattice)
            .status,
        LatticeStatus::Complete);
    const auto head_end = 1 + random.Next(length - 1);
    LatticeConstraints constraints;
    constraints.word_boundaries = {head_end};

    const auto full = Search(lattice, *matrix, 4, constraints);
    ASSERT_EQ(full.status, LatticeStatus::Complete);
    for (const auto& path : full.paths)
      EXPECT_TRUE(std::any_of(path.words.begin(), path.words.end(),
                              [&](const LatticeWord& word) { return word.begin == head_end; }))
          << "seed " << seed;

    LatticeQuery query;
    query.max_paths = 4;
    query.constraints = constraints;
    query.head_only = true;
    const auto heads = SearchLattice(lattice, query);
    ASSERT_EQ(heads.status, LatticeStatus::Complete);
    ASSERT_FALSE(heads.paths.empty()) << "seed " << seed;
    for (const auto& path : heads.paths) {
      ASSERT_FALSE(path.words.empty());
      EXPECT_EQ(path.words.back().end, head_end) << "seed " << seed;
      EXPECT_EQ(path.segments.back().end, head_end) << "seed " << seed;
    }
    // A word boundary with a segment break and a segment join: the break and the join rule the
    // transitions, and the word boundary still only drops the nodes across it.
    LatticeConstraints mixed = constraints;
    const auto break_at = 1 + random.Next(length - 1);
    const auto join_at = 1 + random.Next(length - 1);
    mixed.segment_breaks = {break_at};
    if (join_at != break_at) mixed.segment_joins = {join_at};
    const auto combined = Search(lattice, *matrix, 4, mixed);
    ASSERT_EQ(combined.status, LatticeStatus::Complete);
    if (!combined.limited) {
      const auto expected_mixed = Enumerate(lattice, matrix->Matrix(), mixed);
      EXPECT_EQ(Summaries(combined),
                std::vector<Summary>(expected_mixed.ranked.begin(),
                                     expected_mixed.ranked.begin() +
                                         std::min<size_t>(4, expected_mixed.ranked.size())))
          << "seed " << seed;
    }
    if (full.limited || heads.limited) continue;
    ++compared;
    const auto expected_full = Enumerate(lattice, matrix->Matrix(), constraints);
    EXPECT_EQ(Summaries(full),
              std::vector<Summary>(
                  expected_full.ranked.begin(),
                  expected_full.ranked.begin() + std::min<size_t>(4, expected_full.ranked.size())))
        << "seed " << seed;
    const auto expected_heads = EnumerateHeads(lattice, matrix->Matrix(), head_end);
    EXPECT_EQ(
        Summaries(heads),
        std::vector<Summary>(expected_heads.begin(),
                             expected_heads.begin() + std::min<size_t>(4, expected_heads.size())))
        << "seed " << seed;
  }
  EXPECT_GE(compared, 100U);
}

// Section 7.3: the rest of the reading is folded into B(r), so its paths take nothing out of
// the 64 x N limit and N head candidates come out where the whole search stops early.
TEST(LatticeSearch, HeadCandidatesFillNPastSixtyFourTimesNPathsOfTheRest) {
  TestMatrix matrix(300, [](uint32_t, uint32_t) { return int16_t{0}; });
  std::vector<Word> words = {
      {"あ", "A", 1, 1, 0}, {"あ", "B", 2, 2, 1000}, {"あ", "C", 3, 3, 2000}};
  // 200 paths of the rest, each cheaper than B: 3 x 64 = 192 takes cannot get past them.
  for (uint16_t id = 10; id < 210; ++id) words.push_back({"い", "X", id, id, int16_t(id - 9)});
  WordVocabulary vocabulary(words);
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("あい", Parameters(matrix, {0, 0, 0, 30000}), vocabularies, {}, lattice).status,
      LatticeStatus::Complete);
  // Precondition: the whole search stops at the limit with one surface.
  const auto whole = Search(lattice, matrix, 3);
  ASSERT_TRUE(whole.limited);
  ASSERT_EQ(whole.paths.size(), 1U);

  LatticeQuery query;
  query.max_paths = 3;
  query.constraints.word_boundaries = {1};
  query.head_only = true;
  const auto heads = SearchLattice(lattice, query);
  EXPECT_EQ(heads.status, LatticeStatus::Complete);
  EXPECT_FALSE(heads.limited);
  // Each cost adds B = 1, the cheapest X (section 3.4 ranks by these costs).
  EXPECT_EQ(Summaries(heads),
            (std::vector<Summary>{{1, "A", {}}, {1001, "B", {}}, {2001, "C", {}}}));
}

// Section 7.3: positions outside 1..n-1 are rejected, and a head search needs one word
// boundary and no other constraint. A stop before the forward pass gives nothing (6.4).
TEST(LatticeSearch, HeadSearchRejectsOtherConstraintsAndStopsBeforeTheForwardPass) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary vocabulary({{"あ", "A", 2, 2}, {"い", "I", 2, 2}, {"あい", "AI", 2, 2}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("あいあ", Parameters(matrix, NoPenalties()), vocabularies, {}, lattice).status,
      LatticeStatus::Complete);
  const auto search = [&](LatticeConstraints constraints, bool head_only) {
    LatticeQuery query;
    query.constraints = std::move(constraints);
    query.head_only = head_only;
    return SearchLattice(lattice, query);
  };
  EXPECT_EQ(search({{}, {}, {0}}, false).status, LatticeStatus::Rejected);
  EXPECT_EQ(search({{}, {}, {3}}, false).status, LatticeStatus::Rejected);
  EXPECT_EQ(search({}, true).status, LatticeStatus::Rejected);
  EXPECT_EQ(search({{}, {}, {1, 2}}, true).status, LatticeStatus::Rejected);
  EXPECT_EQ(search({{2}, {}, {1}}, true).status, LatticeStatus::Rejected);
  EXPECT_EQ(search({{}, {2}, {1}}, true).status, LatticeStatus::Rejected);
  // A word boundary at 1 keeps あい out of the head: A only (and the unknown-word あ).
  const auto heads = search({{}, {}, {1}}, true);
  ASSERT_EQ(heads.status, LatticeStatus::Complete);
  ASSERT_FALSE(heads.paths.empty());
  for (const auto& path : heads.paths) EXPECT_EQ(path.words.back().end, 1U);
  EXPECT_EQ(heads.paths.front().Surface(), "A");

  std::atomic<bool> cancel{true};
  LatticeQuery stopped;
  stopped.constraints.word_boundaries = {1};
  stopped.head_only = true;
  stopped.limits.cancel = &cancel;
  const auto aborted = SearchLattice(lattice, stopped);
  EXPECT_EQ(aborted.status, LatticeStatus::Aborted);
  EXPECT_TRUE(aborted.paths.empty());
}

// Section 6.4 for a head search: a stop after the forward pass gives its best head path, whose
// cost includes B(r) like the paths of a search that runs to the end.
TEST(LatticeSearch, HeadSearchStoppedAfterTheForwardPassGivesItsBestHeadPath) {
  TestMatrix matrix(4, [](uint32_t right, uint32_t left) {
    return static_cast<int16_t>((right * 3 + left) % 4);
  });
  WordVocabulary vocabulary({{"あ", "A", 2, 2, 10},
                             {"あ", "B", 3, 3, 20},
                             {"い", "I", 2, 3, 10},
                             {"あい", "AI", 3, 2, 30}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(BuildLattice("あいあい", Parameters(matrix, {0, 0, 10, 200}), vocabularies, {}, lattice)
                .status,
            LatticeStatus::Complete);
  const auto head_query = [](const std::atomic<bool>* cancel) {
    LatticeQuery query;
    query.max_paths = 4;
    query.constraints.word_boundaries = {2};
    query.head_only = true;
    query.limits.cancel = cancel;
    return query;
  };
  const auto full = SearchLattice(lattice, head_query(nullptr));
  ASSERT_EQ(full.status, LatticeStatus::Complete);
  ASSERT_GE(full.paths.size(), 2U);
  const auto expected = EnumerateHeads(lattice, matrix.Matrix(), 2);
  ASSERT_FALSE(expected.empty());
  EXPECT_EQ(full.paths[0].cost, expected[0].cost);

  std::atomic<bool> flag{false};
  auto stopped = head_query(&flag);
  stopped.limits.on_stage = [&](LatticeStage reached) {
    if (reached == LatticeStage::Forward) flag = true;
  };
  const auto truncated = SearchLattice(lattice, stopped);
  EXPECT_EQ(truncated.status, LatticeStatus::Truncated);
  ASSERT_EQ(truncated.paths.size(), 1U);
  EXPECT_EQ(truncated.paths[0].cost, expected[0].cost);
  EXPECT_EQ(truncated.paths[0].words.back().end, 2U);
}

// Section 6.3: equal costs are ordered by surface bytes; one surface keeps its smallest
// segment-boundary list.
TEST(LatticeSearch, TiesAreOrderedBySurfaceThenBoundaries) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary vocabulary({{"あ", "A", 2, 2}, {"い", "I", 2, 2}, {"あい", "AI", 2, 2}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("あい", Parameters(matrix, NoPenalties()), vocabularies, {}, lattice).status,
      LatticeStatus::Complete);
  const auto result = Search(lattice, matrix, 8);
  ASSERT_EQ(result.status, LatticeStatus::Complete);
  const std::vector<Summary> expected = {
      {0, "AI", {}}, {0, "Aい", {1}}, {0, "あI", {1}}, {0, "あい", {}}};
  EXPECT_EQ(Summaries(result), expected);
  ASSERT_EQ(result.paths.size(), 4U);
  // [AI] and [A][I] share the surface; the one without a boundary is kept.
  EXPECT_EQ(result.paths[0].words.size(), 1U);
  // Unknown-word nodes in a row stay in one segment (section 7.1).
  EXPECT_EQ(result.paths[3].segments.size(), 1U);
  // The same input gives the same order.
  EXPECT_EQ(Summaries(Search(lattice, matrix, 8)), expected);
}

TEST(LatticeSearch, SegmentsAttachFunctionWordsAndPrefixes) {
  TestMatrix matrix(8, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary vocabulary({
      {"わたし", "私", 2, 2, 0},
      {"は", "は", 3, 3, 0, LatticeWordClass::Function},
      {"お", "お", 4, 4, 0, LatticeWordClass::Prefix},
      {"ちゃ", "茶", 2, 2, 0},
      {"を", "を", 3, 3, 0, LatticeWordClass::Function},
  });
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  const auto run = [&](std::string_view reading) {
    Lattice lattice;
    EXPECT_EQ(BuildLattice(reading, Parameters(matrix, {0, 0, 0, 10000}), vocabularies, {}, lattice)
                  .status,
              LatticeStatus::Complete);
    auto result = Search(lattice, matrix, 1);
    EXPECT_EQ(result.paths.size(), 1U);
    return result.paths.empty() ? LatticePath{} : result.paths[0];
  };
  const auto sentence = run("わたしはおちゃを");
  EXPECT_EQ(sentence.Surface(), "私はお茶を");
  ASSERT_EQ(sentence.segments.size(), 2U);
  EXPECT_EQ(sentence.segments[0].begin, 0U);
  EXPECT_EQ(sentence.segments[0].end, 4U);
  EXPECT_EQ(sentence.segments[0].word_count, 2U);
  EXPECT_EQ(sentence.segments[0].head, 0U);
  EXPECT_EQ(sentence.segments[1].begin, 4U);
  EXPECT_EQ(sentence.segments[1].first_word, 2U);
  EXPECT_EQ(sentence.segments[1].word_count, 3U);
  EXPECT_EQ(sentence.segments[1].head, 3U);  // 茶: the prefix is skipped.
  // A path that starts with a function word: that segment has no head (section 7.1).
  const auto leading = run("はわたし");
  ASSERT_EQ(leading.segments.size(), 2U);
  EXPECT_EQ(leading.segments[0].head, kNoLatticeHead);
  EXPECT_EQ(leading.segments[1].head, 1U);
}

TEST(LatticeSearch, UnknownOnlyReadingStillHasAPath) {
  TestMatrix matrix(2, [](uint32_t, uint32_t) { return int16_t{5}; });
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("ぬぬぬ", Parameters(matrix, {6000, 0, 3000, 20000}), {}, {}, lattice).status,
      LatticeStatus::Complete);
  const auto result = Search(lattice, matrix, 8);
  ASSERT_EQ(result.status, LatticeStatus::Complete);
  ASSERT_EQ(result.paths.size(), 1U);
  EXPECT_EQ(result.paths[0].Surface(), "ぬぬぬ");
  EXPECT_EQ(result.paths[0].cost, 3 * 23000 + 4 * 5);
  ASSERT_EQ(result.paths[0].segments.size(), 1U);
  EXPECT_EQ(result.paths[0].segments[0].head, 0U);
  EXPECT_EQ(result.paths[0].words[0].word_class, LatticeWordClass::Unknown);
}

TEST(LatticeBuild, PenaltiesAndFoldingAcrossVocabularies) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary first(
      {{"か", "カ", 2, 2, 100, LatticeWordClass::Independent, LatticeScript::KatakanaVariant},
       {"か", "蚊", 2, 2, 500}});
  WordVocabulary second(
      {{"か", "カ", 2, 2, 50, LatticeWordClass::Independent, LatticeScript::KatakanaVariant},
       {"か", "カ", 2, 2, 10, LatticeWordClass::Independent, LatticeScript::KatakanaOwn},
       {"か", "蚊", 2, 2, 700}});
  const ILatticeVocabulary* vocabularies[] = {&first, &second};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("か", Parameters(matrix, {6000, 40, 3000, 20000}), vocabularies, {}, lattice)
          .status,
      LatticeStatus::Complete);
  std::vector<std::tuple<std::string, int32_t, uint32_t>> nodes;
  for (const auto& node : lattice.Nodes())
    nodes.emplace_back(std::string(node.surface), node.cost, node.source);
  // Same word, ids and spelling: the cheaper one survives in vocabulary order. Another
  // spelling kind stays a separate node. The unknown-word node comes last.
  const std::vector<std::tuple<std::string, int32_t, uint32_t>> expected = {
      {"蚊", 3500, 0}, {"カ", 9050, 1}, {"カ", 3050, 1}, {"か", 23000, kLatticeUnknownSource}};
  EXPECT_EQ(nodes, expected);
}

TEST(LatticeBuild, RejectsBadInputAndEntries) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary vocabulary({{"あ", "A", 2, 2}, {"あ", "B", 9, 2}, {"あ", "", 2, 2}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  const auto parameters = Parameters(matrix, NoPenalties());
  EXPECT_EQ(BuildLattice("", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Rejected);
  EXPECT_EQ(BuildLattice("\xff", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Rejected);
  std::string long_reading;
  for (uint32_t i = 0; i <= kMaxLatticeReading; ++i) long_reading += "あ";
  EXPECT_EQ(BuildLattice(long_reading, parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Rejected);
  EXPECT_EQ(BuildLattice(long_reading.substr(3), parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Complete);
  // Id 9 is outside the matrix and the empty surface has nothing to show.
  const auto built = BuildLattice("あ", parameters, vocabularies, {}, lattice);
  EXPECT_EQ(built.status, LatticeStatus::Complete);
  EXPECT_EQ(built.rejected_entries, 2U);
  EXPECT_EQ(lattice.Nodes().size(), 2U);
  // A reading length that ends inside a character.
  WordVocabulary split({{"\xe3\x81", "X", 2, 2}});
  const ILatticeVocabulary* split_vocabularies[] = {&split};
  EXPECT_EQ(BuildLattice("あ", parameters, split_vocabularies, {}, lattice).rejected_entries, 1U);

  ASSERT_EQ(BuildLattice("あい", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Complete);
  LatticeConstraints outside;
  outside.segment_breaks = {2};
  EXPECT_EQ(Search(lattice, matrix, 4, outside).status, LatticeStatus::Rejected);
  LatticeConstraints zero;
  zero.segment_joins = {0};
  EXPECT_EQ(Search(lattice, matrix, 4, zero).status, LatticeStatus::Rejected);
  EXPECT_TRUE(Search(lattice, matrix, 0).paths.empty());
  // One position both broken and joined: no path satisfies both.
  LatticeConstraints conflict;
  conflict.segment_breaks = {1};
  conflict.segment_joins = {1};
  const auto none = Search(lattice, matrix, 4, conflict);
  EXPECT_EQ(none.status, LatticeStatus::Complete);
  EXPECT_TRUE(none.paths.empty());
  LatticeConstraints only_break;
  only_break.segment_breaks = {1};
  EXPECT_FALSE(Search(lattice, matrix, 4, only_break).paths.empty());
  // A lattice that was never built has no matrix to search with.
  Lattice unbuilt;
  EXPECT_EQ(SearchLattice(unbuilt, LatticeQuery{}).status, LatticeStatus::Rejected);
}

TEST(LatticeBuild, VocabularyFailureAndInvalidSurfaceGiveNoPaths) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary failing({{"あ", "A", 2, 2}});
  failing.Fail();
  const ILatticeVocabulary* vocabularies[] = {&failing};
  Lattice lattice;
  EXPECT_EQ(BuildLattice("あ", Parameters(matrix, NoPenalties()), vocabularies, {}, lattice).status,
            LatticeStatus::Failed);
  WordVocabulary broken({{"あ", "\xc3", 2, 2, -100}});
  const ILatticeVocabulary* broken_vocabularies[] = {&broken};
  ASSERT_EQ(BuildLattice("あ", Parameters(matrix, NoPenalties()), broken_vocabularies, {}, lattice)
                .status,
            LatticeStatus::Complete);
  const auto result = Search(lattice, matrix, 4);
  EXPECT_EQ(result.status, LatticeStatus::Failed);
  EXPECT_TRUE(result.paths.empty());
}

// Section 6.2: at most 64 x N complete paths are taken out.
TEST(LatticeSearch, TakesAtMostSixtyFourCompletePathsPerRequestedPath) {
  TestMatrix matrix(300, [](uint32_t, uint32_t) { return int16_t{0}; });
  std::vector<Word> words;
  for (uint16_t id = 1; id <= 200; ++id) words.push_back({"あ", "X", id, id, int16_t(id)});
  words.push_back({"あ", "Y", 1, 1, 1000});
  WordVocabulary vocabulary(words);
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("あ", Parameters(matrix, {0, 0, 0, 30000}), vocabularies, {}, lattice).status,
      LatticeStatus::Complete);
  const auto limited = Search(lattice, matrix, 2);
  EXPECT_EQ(limited.status, LatticeStatus::Complete);
  EXPECT_TRUE(limited.limited);
  ASSERT_EQ(limited.paths.size(), 1U);
  EXPECT_EQ(limited.paths[0].Surface(), "X");
  const auto enough = Search(lattice, matrix, 4);
  EXPECT_FALSE(enough.limited);
  ASSERT_EQ(enough.paths.size(), 3U);
  EXPECT_EQ(enough.paths[1].Surface(), "Y");
}

// Section 6.4: a stop before the forward pass ends gives nothing; after it, the best path only.
TEST(LatticeSearch, CancelAndDeadlineFollowSection64) {
  TestMatrix matrix(4, [](uint32_t right, uint32_t left) {
    return static_cast<int16_t>((right * 3 + left) % 4);
  });
  WordVocabulary vocabulary({{"あ", "A", 2, 2, 10},
                             {"あ", "B", 3, 3, 20},
                             {"い", "I", 2, 3, 10},
                             {"あい", "AI", 3, 2, 30}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  const auto parameters = Parameters(matrix, {0, 0, 10, 200});
  Lattice lattice;
  ASSERT_EQ(BuildLattice("あいあい", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Complete);
  const auto full = Search(lattice, matrix, 4);
  ASSERT_EQ(full.paths.size(), 4U);

  std::atomic<bool> cancel{true};
  LatticeLimits cancelled;
  cancelled.cancel = &cancel;
  EXPECT_EQ(BuildLattice("あいあい", parameters, vocabularies, cancelled, lattice).status,
            LatticeStatus::Aborted);
  LatticeLimits late;
  late.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  EXPECT_EQ(BuildLattice("あいあい", parameters, vocabularies, late, lattice).status,
            LatticeStatus::Aborted);

  ASSERT_EQ(BuildLattice("あいあい", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Complete);
  const auto stop_at = [&](LatticeStage stage) {
    std::atomic<bool> flag{false};
    LatticeQuery query;
    query.max_paths = 4;
    query.limits.cancel = &flag;
    query.limits.on_stage = [&, stage](LatticeStage reached) {
      if (reached == stage) flag = true;
    };
    // The Built stage is reported by BuildLattice, so it is replayed here before searching.
    if (stage == LatticeStage::Built) flag = true;
    return SearchLattice(lattice, query);
  };
  const auto before = stop_at(LatticeStage::Built);
  EXPECT_EQ(before.status, LatticeStatus::Aborted);
  EXPECT_TRUE(before.paths.empty());
  // After the forward pass but before A* settles a path: the forward pass's best path.
  const auto after = stop_at(LatticeStage::Forward);
  EXPECT_EQ(after.status, LatticeStatus::Truncated);
  ASSERT_EQ(after.paths.size(), 1U);
  EXPECT_EQ(after.paths[0].cost, full.paths[0].cost);
  // After A* settles its first path: that path, and nothing after it.
  const auto settled = stop_at(LatticeStage::Settled);
  EXPECT_EQ(settled.status, LatticeStatus::Truncated);
  ASSERT_EQ(settled.paths.size(), 1U);
  EXPECT_EQ(settled.paths[0].Surface(), full.paths[0].Surface());
  EXPECT_EQ(settled.paths[0].cost, full.paths[0].cost);
  // A deadline that passes after the forward pass truncates the same way as cancel.
  LatticeQuery timed;
  timed.max_paths = 4;
  timed.limits.on_stage = [&timed](LatticeStage reached) {
    if (reached == LatticeStage::Forward)
      timed.limits.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  };
  const auto expired = SearchLattice(lattice, timed);
  EXPECT_EQ(expired.status, LatticeStatus::Truncated);
  ASSERT_EQ(expired.paths.size(), 1U);
  EXPECT_EQ(expired.paths[0].cost, full.paths[0].cost);

  // BuildLattice reports Built after the lattice is complete.
  std::atomic<bool> flag{false};
  LatticeLimits staged;
  staged.cancel = &flag;
  staged.on_stage = [&](LatticeStage reached) {
    if (reached == LatticeStage::Built) flag = true;
  };
  EXPECT_EQ(BuildLattice("あいあい", parameters, vocabularies, staged, lattice).status,
            LatticeStatus::Complete);
  EXPECT_TRUE(flag.load());
}

// user-dictionary-pos-spec section 5.2 literally: the smallest cost of every BOS-to-EOS path,
// and the paths that hold a marked node ranked as spec section 6.3 ranks them, folded by surface.
struct MarkedExhaustive {
  int32_t best{};
  std::vector<Summary> marked;
};

MarkedExhaustive EnumerateMarked(const Lattice& lattice, const ConnectionMatrix& matrix) {
  struct Full {
    Summary summary;
    std::vector<uint32_t> word_bounds;
    std::vector<std::tuple<uint16_t, uint16_t, uint16_t>> ids;
  };
  MarkedExhaustive result;
  result.best = INT32_MAX;
  std::vector<Full> marked;
  const auto& nodes = lattice.Nodes();
  std::vector<uint32_t> path;
  std::function<void(uint32_t)> walk = [&](uint32_t position) {
    if (position == lattice.Length()) {
      Full full;
      int32_t cost = 0;
      uint16_t right = matrix.RightIndex(0);
      bool holds_marked = false;
      for (size_t i = 0; i < path.size(); ++i) {
        const auto& node = nodes[path[i]];
        cost += matrix.Cost(right, node.left_index) + node.cost;
        right = node.right_index;
        holds_marked = holds_marked || node.marked;
        full.summary.surface.append(node.surface);
        full.ids.emplace_back(node.left_id, node.right_id, node.pos);
        if (i == 0) continue;
        full.word_bounds.push_back(node.begin);
        if (IsBoundary(nodes[path[i - 1]].word_class, node.word_class))
          full.summary.segment_bounds.push_back(node.begin);
      }
      full.summary.cost = cost + matrix.Cost(right, matrix.LeftIndex(0));
      result.best = std::min(result.best, full.summary.cost);
      if (holds_marked) marked.push_back(std::move(full));
      return;
    }
    for (const auto index : lattice.BeginningAt(position)) {
      path.push_back(index);
      walk(nodes[index].end);
      path.pop_back();
    }
  };
  walk(0);
  std::sort(marked.begin(), marked.end(), [](const Full& a, const Full& b) {
    return std::tie(a.summary.cost, a.summary.surface, a.summary.segment_bounds, a.word_bounds,
                    a.ids) < std::tie(b.summary.cost, b.summary.surface, b.summary.segment_bounds,
                                      b.word_bounds, b.ids);
  });
  std::set<std::string> seen;
  for (const auto& full : marked)
    if (seen.insert(full.summary.surface).second) result.marked.push_back(full.summary);
  return result;
}

LatticeResult SearchMarked(const Lattice& lattice, size_t max_paths, LatticeLimits limits = {}) {
  LatticeQuery query;
  query.max_paths = max_paths;
  query.marked_only = true;
  query.limits = std::move(limits);
  return SearchLattice(lattice, query);
}

// M71-B (DEV-2137, user-dictionary-pos-spec section 5.2): with the bit in the state, the best
// path through a marked node and the smallest cost of any path match exhaustive enumeration,
// and so do the next paths through a marked node.
TEST(LatticeSearch, MarkedPathsMatchExhaustiveEnumeration) {
  size_t with_marked = 0, compared = 0;
  for (uint32_t seed = 1; seed <= 150; ++seed) {
    Random random(seed * 104729);
    const auto matrix = RandomMatrix(random);
    ASSERT_TRUE(matrix->Parsed());
    auto words = RandomWords(random);
    for (auto& word : words) word.marked = random.Next(3) == 0;
    WordVocabulary vocabulary(words);
    const ILatticeVocabulary* vocabularies[] = {&vocabulary};
    const auto reading = RandomKana(random, 2 + random.Next(4));
    Lattice lattice;
    ASSERT_EQ(
        BuildLattice(reading, Parameters(*matrix, {0, 0, 100, 900}), vocabularies, {}, lattice)
            .status,
        LatticeStatus::Complete);
    const auto expected = EnumerateMarked(lattice, matrix->Matrix());
    const auto best = SearchMarked(lattice, 1);
    ASSERT_EQ(best.status, LatticeStatus::Complete) << "seed " << seed;
    ASSERT_TRUE(best.best_cost) << "seed " << seed;
    EXPECT_EQ(*best.best_cost, expected.best) << "seed " << seed;
    if (expected.marked.empty()) {
      EXPECT_TRUE(best.paths.empty()) << "seed " << seed;
      continue;
    }
    ++with_marked;
    ASSERT_EQ(best.paths.size(), 1U) << "seed " << seed;
    EXPECT_EQ(Summarize(best.paths[0]), expected.marked[0]) << "seed " << seed;
    const auto nbest = SearchMarked(lattice, 4);
    if (nbest.limited) continue;
    ++compared;
    const std::vector<Summary> top(
        expected.marked.begin(),
        expected.marked.begin() + std::min<size_t>(4, expected.marked.size()));
    EXPECT_EQ(Summaries(nbest), top) << "seed " << seed;
  }
  EXPECT_GE(with_marked, 50U);
  EXPECT_GE(compared, 40U);
}

// Section 5.2 with section 4.2's folding and section 6.4's stops.
TEST(LatticeSearch, MarkedSearchFoldsMarksAndFollowsTheStops) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  const auto parameters = Parameters(matrix, {0, 0, 0, 30000});
  // A marked word folded into the same cheaper unmarked word marks the node that survives.
  WordVocabulary same({{"か", "蚊", 2, 2, 100},
                       {"か", "蚊", 2, 2, 500, LatticeWordClass::Independent, LatticeScript::Other,
                        kNoLatticePos, true}});
  const ILatticeVocabulary* same_vocabularies[] = {&same};
  Lattice folded;
  ASSERT_EQ(BuildLattice("か", parameters, same_vocabularies, {}, folded).status,
            LatticeStatus::Complete);
  ASSERT_EQ(folded.Nodes().size(), 2U);
  EXPECT_TRUE(folded.Nodes()[0].marked);
  EXPECT_EQ(folded.Nodes()[0].cost, 100);
  const auto through_folded = SearchMarked(folded, 1);
  ASSERT_EQ(through_folded.paths.size(), 1U);
  EXPECT_EQ(through_folded.paths[0].cost, 100);

  WordVocabulary vocabulary({{"か", "蚊", 2, 2, 100},
                             {"か", "可", 2, 2, 500, LatticeWordClass::Independent,
                              LatticeScript::Other, kNoLatticePos, true}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(BuildLattice("かか", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Complete);
  // The plain search ignores the mark: the cheaper word on both positions.
  const auto plain = Search(lattice, matrix, 4);
  ASSERT_FALSE(plain.paths.empty());
  EXPECT_EQ(plain.paths[0].Surface(), "蚊蚊");
  EXPECT_EQ(plain.paths[0].cost, 200);
  EXPECT_FALSE(plain.best_cost);
  // The marked search takes the marked word once, and the cheaper one elsewhere; 可蚊 and 蚊可
  // tie and go by their surface bytes (section 6.3).
  const auto marked = SearchMarked(lattice, 4);
  ASSERT_EQ(marked.status, LatticeStatus::Complete);
  ASSERT_GE(marked.paths.size(), 2U);
  EXPECT_EQ(marked.paths[0].Surface(), "可蚊");
  EXPECT_EQ(marked.paths[0].cost, 600);
  EXPECT_EQ(marked.paths[1].Surface(), "蚊可");
  ASSERT_TRUE(marked.best_cost);
  EXPECT_EQ(*marked.best_cost, 200);

  // No marked word: no path, and still the smallest cost of any path.
  WordVocabulary unmarked({{"か", "蚊", 2, 2, 100}, {"か", "可", 2, 2, 500}});
  const ILatticeVocabulary* unmarked_vocabularies[] = {&unmarked};
  Lattice plain_lattice;
  ASSERT_EQ(BuildLattice("かか", parameters, unmarked_vocabularies, {}, plain_lattice).status,
            LatticeStatus::Complete);
  const auto none = SearchMarked(plain_lattice, 1);
  EXPECT_EQ(none.status, LatticeStatus::Complete);
  EXPECT_TRUE(none.paths.empty());
  ASSERT_TRUE(none.best_cost);
  EXPECT_EQ(*none.best_cost, 200);

  // The reading as typed only: no constraints and no head search.
  LatticeQuery constrained;
  constrained.marked_only = true;
  constrained.constraints.segment_breaks = {1};
  EXPECT_EQ(SearchLattice(lattice, constrained).status, LatticeStatus::Rejected);
  LatticeQuery head;
  head.marked_only = true;
  head.head_only = true;
  head.constraints.word_boundaries = {1};
  EXPECT_EQ(SearchLattice(lattice, head).status, LatticeStatus::Rejected);

  // Section 6.4: a stop before the forward pass ends gives nothing, not even best_cost; after
  // it, the forward pass's best marked path.
  std::atomic<bool> cancel{true};
  LatticeLimits cancelled;
  cancelled.cancel = &cancel;
  const auto aborted = SearchMarked(lattice, 4, cancelled);
  EXPECT_EQ(aborted.status, LatticeStatus::Aborted);
  EXPECT_TRUE(aborted.paths.empty());
  EXPECT_FALSE(aborted.best_cost);
  std::atomic<bool> flag{false};
  LatticeLimits after_forward;
  after_forward.cancel = &flag;
  after_forward.on_stage = [&](LatticeStage reached) {
    if (reached == LatticeStage::Forward) flag = true;
  };
  const auto truncated = SearchMarked(lattice, 4, after_forward);
  EXPECT_EQ(truncated.status, LatticeStatus::Truncated);
  ASSERT_EQ(truncated.paths.size(), 1U);
  EXPECT_EQ(truncated.paths[0].cost, 600);
  ASSERT_TRUE(truncated.best_cost);
  EXPECT_EQ(*truncated.best_cost, 200);
}

LatticeResult SearchAlternatives(const Lattice& lattice, size_t max_paths, size_t alternative_paths,
                                 LatticeLimits limits = {}) {
  LatticeQuery query;
  query.max_paths = max_paths;
  query.alternative_paths = alternative_paths;
  query.limits = std::move(limits);
  return SearchLattice(lattice, query);
}

// Spec section 6.2 (DEV-2365): the last paths become the best paths through another word over
// the span of an independent word of the first path, and a surface the search also found keeps
// the search's path.
TEST(LatticeSearch, AlternativePathsReplaceTheLastPaths) {
  TestMatrix matrix(4, [](uint32_t, uint32_t) { return int16_t{0}; });
  WordVocabulary vocabulary({{"あい", "甲", 2, 2, 0},
                             {"あい", "乙", 2, 2, 5000},
                             {"あい", "ay", 2, 2, 8000},
                             {"あい", "ax", 2, 2, 9000},
                             {"あ", "a", 2, 2, 100},
                             {"あ", "b", 2, 2, 150},
                             {"い", "x", 2, 2, 100},
                             {"い", "y", 2, 2, 200},
                             {"い", "z", 2, 2, 300}});
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  const auto parameters = Parameters(matrix, {0, 0, 0, 30000});
  Lattice lattice;
  ASSERT_EQ(BuildLattice("あい", parameters, vocabularies, {}, lattice).status,
            LatticeStatus::Complete);
  const std::vector<Summary> exact = {
      {0, "甲", {}}, {200, "ax", {1}}, {250, "bx", {1}}, {300, "ay", {1}}};
  EXPECT_EQ(Summaries(SearchAlternatives(lattice, 4, 0)), exact);
  // One: 乙 over the span of 甲 takes the last place.
  const auto one = SearchAlternatives(lattice, 4, 1);
  ASSERT_EQ(one.status, LatticeStatus::Complete);
  EXPECT_FALSE(one.limited);
  const std::vector<Summary> with_one = {
      {0, "甲", {}}, {200, "ax", {1}}, {250, "bx", {1}}, {5000, "乙", {}}};
  EXPECT_EQ(Summaries(one), with_one);
  ASSERT_EQ(one.paths.size(), 4U);
  ASSERT_EQ(one.paths[3].segments.size(), 1U);
  EXPECT_EQ(one.paths[3].segments[0].head, 0U);
  EXPECT_EQ(one.paths[3].words[0].word_class, LatticeWordClass::Independent);
  // Two: the next alternative is the word ay at 8000, but the search found the surface ay at
  // 300 as a and y, so that path stays; the paths after the first two go by cost.
  const std::vector<Summary> with_two = {
      {0, "甲", {}}, {200, "ax", {1}}, {300, "ay", {1}}, {5000, "乙", {}}};
  EXPECT_EQ(Summaries(SearchAlternatives(lattice, 4, 2)), with_two);
  // At most max_paths - 1: the first path stays, and the word ax keeps the search's ax.
  EXPECT_EQ(Summaries(SearchAlternatives(lattice, 4, 10)), with_two);
  EXPECT_EQ(Summaries(SearchAlternatives(lattice, 1, 1)), std::vector<Summary>{exact[0]});

  // Constraints and head_only search as they do without alternatives.
  for (const bool head_only : {false, true}) {
    LatticeQuery query;
    query.max_paths = 4;
    query.head_only = head_only;
    query.constraints.word_boundaries = {1};
    const auto plain = SearchLattice(lattice, query);
    ASSERT_EQ(plain.status, LatticeStatus::Complete);
    query.alternative_paths = 2;
    EXPECT_EQ(Summaries(SearchLattice(lattice, query)), Summaries(plain)) << head_only;
    if (!head_only) {
      const std::vector<Summary> split = {
          {200, "ax", {1}}, {250, "bx", {1}}, {300, "ay", {1}}, {350, "by", {1}}};
      EXPECT_EQ(Summaries(plain), split);
    }
  }
  // So does marked_only: the alternative bx does not hold the marked a.
  WordVocabulary marked_vocabulary({{"あ", "a", 2, 2, 100, LatticeWordClass::Independent,
                                     LatticeScript::Other, kNoLatticePos, true},
                                    {"あ", "b", 2, 2, 150},
                                    {"い", "x", 2, 2, 100},
                                    {"い", "y", 2, 2, 200},
                                    {"い", "z", 2, 2, 300}});
  const ILatticeVocabulary* marked_vocabularies[] = {&marked_vocabulary};
  Lattice marked;
  ASSERT_EQ(BuildLattice("あい", parameters, marked_vocabularies, {}, marked).status,
            LatticeStatus::Complete);
  const auto marked_plain = SearchMarked(marked, 3);
  ASSERT_EQ(marked_plain.status, LatticeStatus::Complete);
  const std::vector<Summary> through_a = {{200, "ax", {1}}, {300, "ay", {1}}, {400, "az", {1}}};
  EXPECT_EQ(Summaries(marked_plain), through_a);
  LatticeQuery marked_query;
  marked_query.max_paths = 3;
  marked_query.marked_only = true;
  marked_query.alternative_paths = 2;
  EXPECT_EQ(Summaries(SearchLattice(marked, marked_query)), through_a);
}

// Section 6.2: a search stopped at 64 x N complete paths still takes its alternatives.
TEST(LatticeSearch, AlternativePathsFollowALimitedSearch) {
  TestMatrix matrix(300, [](uint32_t, uint32_t) { return int16_t{0}; });
  std::vector<Word> words;
  for (uint16_t id = 1; id <= 200; ++id) words.push_back({"あ", "X", id, id, int16_t(id)});
  words.push_back({"あ", "Y", 1, 1, 1000});
  WordVocabulary vocabulary(words);
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("あ", Parameters(matrix, {0, 0, 0, 30000}), vocabularies, {}, lattice).status,
      LatticeStatus::Complete);
  ASSERT_TRUE(SearchAlternatives(lattice, 2, 0).limited);
  const auto result = SearchAlternatives(lattice, 2, 1);
  EXPECT_EQ(result.status, LatticeStatus::Complete);
  EXPECT_TRUE(result.limited);
  const std::vector<Summary> expected = {{1, "X", {}}, {1000, "Y", {}}};
  EXPECT_EQ(Summaries(result), expected);
}

// Section 6.2: a stop that the backward search did not look at stops the pass for alternatives,
// which leaves the search's paths as they are.
TEST(LatticeSearch, AlternativePathsStopWithSection64) {
  TestMatrix matrix(200, [](uint32_t, uint32_t) { return int16_t{0}; });
  // 64 x N words X of one cost: A* settles X with its last take, so the limit ends the search
  // right after it reports Settled, before it looks at a stop.
  std::vector<Word> words;
  for (uint16_t id = 1; id <= 128; ++id) words.push_back({"あ", "X", id, id, 1});
  words.push_back({"あ", "Y", 1, 1, 1000});
  WordVocabulary vocabulary(words);
  const ILatticeVocabulary* vocabularies[] = {&vocabulary};
  Lattice lattice;
  ASSERT_EQ(
      BuildLattice("あ", Parameters(matrix, {0, 0, 0, 30000}), vocabularies, {}, lattice).status,
      LatticeStatus::Complete);
  const std::vector<Summary> search = {{1, "X", {}}};
  const std::vector<Summary> with_alternative = {{1, "X", {}}, {1000, "Y", {}}};
  ASSERT_EQ(Summaries(SearchAlternatives(lattice, 2, 1)), with_alternative);
  std::atomic<bool> flag{false};
  LatticeLimits settled;
  settled.cancel = &flag;
  settled.on_stage = [&](LatticeStage reached) {
    if (reached == LatticeStage::Settled) flag = true;
  };
  const auto without = SearchAlternatives(lattice, 2, 0, settled);
  ASSERT_EQ(without.status, LatticeStatus::Complete);
  ASSERT_TRUE(without.limited);
  ASSERT_EQ(Summaries(without), search);
  flag = false;
  const auto stopped = SearchAlternatives(lattice, 2, 1, settled);
  EXPECT_EQ(stopped.status, LatticeStatus::Complete);
  EXPECT_TRUE(stopped.limited);
  EXPECT_EQ(Summaries(stopped), search);
}

// Every BOS-to-EOS path with its nodes, in the section 6.3 order.
struct NodePath {
  Summary summary;
  std::vector<uint32_t> word_bounds;
  std::vector<std::tuple<uint16_t, uint16_t, uint16_t>> ids;
  std::vector<uint32_t> nodes;
};

std::vector<NodePath> EnumerateNodePaths(const Lattice& lattice, const ConnectionMatrix& matrix) {
  std::vector<NodePath> all;
  const auto& nodes = lattice.Nodes();
  std::vector<uint32_t> path;
  std::function<void(uint32_t)> walk = [&](uint32_t position) {
    if (position == lattice.Length()) {
      NodePath full;
      full.nodes = path;
      uint16_t right = matrix.RightIndex(0);
      for (size_t i = 0; i < path.size(); ++i) {
        const auto& node = nodes[path[i]];
        full.summary.cost += matrix.Cost(right, node.left_index) + node.cost;
        right = node.right_index;
        full.summary.surface.append(node.surface);
        full.ids.emplace_back(node.left_id, node.right_id, node.pos);
        if (i == 0) continue;
        full.word_bounds.push_back(node.begin);
        if (IsBoundary(nodes[path[i - 1]].word_class, node.word_class))
          full.summary.segment_bounds.push_back(node.begin);
      }
      full.summary.cost += matrix.Cost(right, matrix.LeftIndex(0));
      all.push_back(std::move(full));
      return;
    }
    for (const auto index : lattice.BeginningAt(position)) {
      path.push_back(index);
      walk(nodes[index].end);
      path.pop_back();
    }
  };
  walk(0);
  std::sort(all.begin(), all.end(), [](const NodePath& a, const NodePath& b) {
    return std::tie(a.summary.cost, a.summary.surface, a.summary.segment_bounds, a.word_bounds,
                    a.ids) < std::tie(b.summary.cost, b.summary.surface, b.summary.segment_bounds,
                                      b.word_bounds, b.ids);
  });
  return all;
}

// Section 6.2 with alternatives, literally: the first max_paths - A ranked paths; then, cheapest
// first, the best path through each other word over the span of an independent word of the
// first path, where a surface among the ranked paths keeps that path; then the rest of the
// ranked paths; all after the first max_paths - A by cost. nullopt when the best path through
// such a word is not unique, which the search may break either way.
std::optional<std::vector<Summary>> EnumerateAlternatives(const Lattice& lattice,
                                                          const ConnectionMatrix& matrix,
                                                          size_t max_paths,
                                                          size_t alternative_paths) {
  const auto all = EnumerateNodePaths(lattice, matrix);
  std::vector<Summary> ranked;
  std::set<std::string> seen;
  for (const auto& path : all)
    if (ranked.size() < max_paths && seen.insert(path.summary.surface).second)
      ranked.push_back(path.summary);
  const auto count = std::min(alternative_paths, max_paths - 1);
  if (all.empty() || count == 0) return ranked;
  const auto& nodes = lattice.Nodes();
  std::vector<std::pair<Summary, std::vector<uint32_t>>> alternatives;
  for (const auto word : all[0].nodes) {
    const auto& node = nodes[word];
    if (node.word_class != LatticeWordClass::Independent) continue;
    for (uint32_t index = 0; index < nodes.size(); ++index) {
      const auto& other = nodes[index];
      if (other.begin != node.begin || other.end != node.end || other.surface == node.surface)
        continue;
      const NodePath* best = nullptr;
      for (const auto& path : all) {
        if (std::find(path.nodes.begin(), path.nodes.end(), index) == path.nodes.end()) continue;
        if (best) {
          if (path.summary.cost == best->summary.cost) return std::nullopt;
          break;
        }
        best = &path;
      }
      if (best) alternatives.emplace_back(best->summary, best->nodes);
    }
  }
  std::sort(alternatives.begin(), alternatives.end(), [](const auto& a, const auto& b) {
    return std::tie(a.first.cost, a.first.surface, a.second) <
           std::tie(b.first.cost, b.first.surface, b.second);
  });
  const auto keep = std::min(max_paths - count, ranked.size());
  std::vector<Summary> result(ranked.begin(), ranked.begin() + keep);
  std::set<std::string> taken;
  for (const auto& summary : result) taken.insert(summary.surface);
  size_t added = 0;
  for (const auto& [summary, path] : alternatives) {
    if (added == count) break;
    if (!taken.insert(summary.surface).second) continue;
    const auto same = std::find_if(ranked.begin() + keep, ranked.end(),
                                   [&](const Summary& s) { return s.surface == summary.surface; });
    result.push_back(same != ranked.end() ? *same : summary);
    ++added;
  }
  for (size_t i = keep; i < ranked.size() && result.size() < max_paths; ++i)
    if (taken.insert(ranked[i].surface).second) result.push_back(ranked[i]);
  std::sort(result.begin() + keep, result.end(), [](const Summary& a, const Summary& b) {
    return std::tie(a.cost, a.surface) < std::tie(b.cost, b.surface);
  });
  return result;
}

TEST(LatticeSearch, AlternativePathsMatchExhaustiveEnumeration) {
  size_t compared = 0, changed = 0;
  for (uint32_t seed = 1; seed <= 200; ++seed) {
    Random random(seed * 7919);
    // Fine-grained costs, so the best path through a word is rarely tied.
    std::vector<int16_t> costs(36);
    for (auto& cost : costs) cost = static_cast<int16_t>(random.Next(1000));
    TestMatrix matrix(6,
                      [&costs](uint32_t right, uint32_t left) { return costs[right * 6 + left]; });
    ASSERT_TRUE(matrix.Parsed());
    auto words = RandomWords(random);
    for (auto& word : words) word.cost = static_cast<int16_t>(random.Next(2000));
    WordVocabulary vocabulary(words);
    const ILatticeVocabulary* vocabularies[] = {&vocabulary};
    const auto reading = RandomKana(random, 2 + random.Next(4));
    Lattice lattice;
    ASSERT_EQ(BuildLattice(reading, Parameters(matrix, {0, 0, 100, 900}), vocabularies, {}, lattice)
                  .status,
              LatticeStatus::Complete);
    for (const auto& [max_paths, alternative_paths] :
         {std::pair<size_t, size_t>{3, 1}, {4, 2}, {8, 2}, {5, 4}}) {
      const auto plain = Search(lattice, matrix, max_paths);
      if (plain.limited) continue;
      const auto expected =
          EnumerateAlternatives(lattice, matrix.Matrix(), max_paths, alternative_paths);
      if (!expected) continue;
      const auto result = SearchAlternatives(lattice, max_paths, alternative_paths);
      ASSERT_EQ(result.status, LatticeStatus::Complete) << "seed " << seed;
      EXPECT_FALSE(result.limited) << "seed " << seed;
      EXPECT_EQ(Summaries(result), *expected) << "seed " << seed << " N " << max_paths;
      ++compared;
      if (Summaries(result) != Summaries(plain)) ++changed;
    }
  }
  EXPECT_GE(compared, 700U);
  // Alternatives that the search's own paths do not already hold.
  EXPECT_GE(changed, 30U);
}

}  // namespace
