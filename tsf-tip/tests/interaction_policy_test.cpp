// The operation policy v1 and its counts (docs/conversion-quality-benchmark-spec.md
// sections 16.5 and 16.9), on a scripted session without a TIP or a Host.
#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "InteractionPolicy.h"

namespace {

using namespace azookey::tsf::test;

using Candidates = std::map<std::string, std::vector<std::string>>;

// The keys of segment-editing-spec section 4 and legacy-parity-spec section 1.2
// over a table of candidates. Each key is one kana.
class ScriptedSession final : public ConversionSession {
 public:
  explicit ScriptedSession(Candidates candidates) : candidates_(std::move(candidates)) {}

  void Type(char key) override {
    sent += key;
    reading_ += Kana(key);
  }

  void Press(InteractionKey key) override {
    const size_t length = Units(reading_).size();
    switch (key) {
      case InteractionKey::Space:
        sent += '_';
        Open(length);
        return;
      case InteractionKey::Down:
        sent += 'v';
        ++selected_;
        return;
      case InteractionKey::ShiftLeft:
        sent += '<';
        Open(end_ > 1 ? end_ - 1 : end_);
        return;
      case InteractionKey::ShiftRight:
        sent += '>';
        Open(end_ == length ? 1 : end_ + 1);
        return;
      case InteractionKey::Backspace: {
        sent += '~';
        auto units = Units(reading_);
        units.pop_back();
        reading_.clear();
        for (const auto& unit : units) reading_ += unit;
        return;
      }
      case InteractionKey::Enter: {
        sent += '!';
        committed_ += SelectedSurface();
        const auto units = Units(reading_);
        reading_.clear();
        for (size_t i = end_; i < units.size(); ++i) reading_ += units[i];
        Open(units.size() - end_);
        return;
      }
    }
  }

  std::vector<std::string> AwaitCandidates(const std::string& reading) override {
    EXPECT_EQ(reading, Segment());
    return List();
  }
  std::string Reading() override { return reading_; }
  std::string SelectedSurface() override {
    const auto list = List();
    return selected_ < list.size() ? list[selected_] : std::string();
  }
  std::string Committed() override { return committed_ + committed_suffix; }

  std::string sent;
  std::string committed_suffix;

 private:
  static std::string Kana(char key) {
    static const std::map<char, std::string> kana = {{'a', "あ"}, {'i', "い"}, {'u', "う"},
                                                     {'e', "え"}, {'o', "お"}, {'k', "か"},
                                                     {'s', "さ"}, {'t', "た"}};
    return kana.at(key);
  }
  static std::vector<std::string> Units(const std::string& text) {
    std::vector<std::string> units;
    for (const char32_t point : InteractionCodePoints(text)) {
      units.emplace_back();
      azookey::core::AppendUtf8(units.back(), point);
    }
    return units;
  }
  void Open(size_t end) {
    end_ = end;
    selected_ = 0;
  }
  std::string Segment() const {
    const auto units = Units(reading_);
    std::string segment;
    for (size_t i = 0; i < end_; ++i) segment += units[i];
    return segment;
  }
  std::vector<std::string> List() const {
    const auto found = candidates_.find(Segment());
    return found == candidates_.end() ? std::vector<std::string>{} : found->second;
  }

  Candidates candidates_;
  std::string reading_;
  std::string committed_;
  size_t end_{0};
  size_t selected_{0};
};

InteractionCase Sentence(std::vector<InteractionSegment> segments) {
  return {"case", {"general"}, "", std::move(segments)};
}

// あい / うえお
InteractionCase TwoSegments() {
  return Sentence({{"ai", "あい", "愛"}, {"ueo", "うえお", "上尾"}});
}

InteractionCounts Counts(int moves, int resizes, int partial, int deletions, int retypes) {
  return {moves, resizes, partial, deletions, retypes};
}

TEST(InteractionPolicyTest, CommitsTheWholeSentenceFromItsCandidates) {
  ScriptedSession first({{"あいうえお", {"愛上尾", "あいうえお"}}});
  const auto unedited = RunInteractionPolicy(TwoSegments(), first);
  EXPECT_EQ(unedited.unreachable, InteractionUnreachable::None);
  EXPECT_EQ(unedited.counts, InteractionCounts{});
  EXPECT_EQ(first.sent, "aiueo_!");

  // The same surface twice: the first position is taken.
  ScriptedSession third({{"あいうえお", {"あ", "い", "愛上尾", "愛上尾"}}});
  const auto moved = RunInteractionPolicy(TwoSegments(), third);
  EXPECT_EQ(moved.unreachable, InteractionUnreachable::None);
  EXPECT_EQ(moved.counts, Counts(2, 0, 0, 0, 0));
  EXPECT_EQ(third.sent, "aiueo_vv!");
}

TEST(InteractionPolicyTest, ResizesTheFirstSegmentWithTheFewerKeys) {
  // Two of five code points: Shift+Right twice beats Shift+Left three times.
  ScriptedSession right(
      {{"あいうえお", {"合言う絵尾"}}, {"あい", {"藍", "愛"}}, {"うえお", {"上尾"}}});
  const auto grown = RunInteractionPolicy(TwoSegments(), right);
  EXPECT_EQ(grown.unreachable, InteractionUnreachable::None);
  EXPECT_EQ(grown.counts, Counts(1, 2, 1, 0, 0));
  EXPECT_EQ(right.sent, "aiueo_>>v!!");

  const auto long_first = Sentence({{"aiu", "あいう", "愛雨"}, {"eo", "えお", "絵尾"}});
  ScriptedSession left({{"あいうえお", {"x"}}, {"あいう", {"愛雨"}}, {"えお", {"y", "絵尾"}}});
  const auto shrunk = RunInteractionPolicy(long_first, left);
  EXPECT_EQ(shrunk.counts, Counts(1, 2, 1, 0, 0));
  EXPECT_EQ(left.sent, "aiueo_<<!v!");

  // Both take two keys: Shift+Left.
  const auto even = Sentence({{"ai", "あい", "愛"}, {"ue", "うえ", "上"}});
  ScriptedSession tie({{"あいうえ", {"x"}}, {"あい", {"愛"}}, {"うえ", {"上"}}});
  EXPECT_EQ(RunInteractionPolicy(even, tie).counts, Counts(0, 2, 1, 0, 0));
  EXPECT_EQ(tie.sent, "aiue_<<!!");
}

TEST(InteractionPolicyTest, RetypesASegmentTheResizeDoesNotOffer) {
  // The resized list differs from the list of the segment typed alone, as the
  // Host's do: the first answer for あい lacks the surface, the second has it.
  class Session final : public ConversionSession {
   public:
    void Type(char key) override { sent += key, typed_ += key; }
    void Press(InteractionKey key) override {
      sent += "_v!<>~"[static_cast<size_t>(key)];
      if (key == InteractionKey::Backspace) typed_.pop_back();
      if (key == InteractionKey::Down) ++selected_;
      if (key == InteractionKey::Enter) committed_ += list_[selected_], typed_.clear();
    }
    std::vector<std::string> AwaitCandidates(const std::string&) override {
      selected_ = 0;
      return list_ = lists[asked_++];
    }
    std::string Reading() override {
      static const std::map<std::string, std::string> readings = {
          {"", ""},       {"a", "あ"},          {"ai", "あい"},    {"aiu", "あいう"},
          {"ue", "うえ"}, {"aiue", "あいうえ"}, {"ueo", "うえお"}, {"aiueo", "あいうえお"}};
      return readings.at(typed_);
    }
    std::string SelectedSurface() override { return list_[selected_]; }
    std::string Committed() override { return committed_; }

    std::string sent;
    std::vector<std::vector<std::string>> lists;

   private:
    std::string typed_;
    std::string committed_;
    std::vector<std::string> list_;
    size_t asked_{0};
    size_t selected_{0};
  };

  Session session;
  session.lists = {{"x"}, {"藍"}, {"藍", "愛"}, {"上", "上尾"}};
  const auto outcome = RunInteractionPolicy(TwoSegments(), session);
  EXPECT_EQ(outcome.unreachable, InteractionUnreachable::None);
  EXPECT_EQ(session.sent, "aiueo_>>~~~~~ai_v!ueo_v!");
  // Retyped: a i Space Down Enter, u e o Space. The last Down is a move again.
  EXPECT_EQ(outcome.counts, Counts(1, 2, 0, 5, 9));
  EXPECT_EQ(outcome.counts.Total(), 17);
}

TEST(InteractionPolicyTest, StopsWhereRetypingCannotHelp) {
  ScriptedSession last({{"あいうえお", {"x"}}, {"あい", {"愛"}}, {"うえお", {"y"}}});
  const auto missing = RunInteractionPolicy(TwoSegments(), last);
  EXPECT_EQ(missing.unreachable, InteractionUnreachable::LastSegmentMissing);
  EXPECT_EQ(last.sent, "aiueo_>>!");

  ScriptedSession retyped({{"あいうえお", {"x"}}, {"あい", {"藍"}}});
  EXPECT_EQ(RunInteractionPolicy(TwoSegments(), retyped).unreachable,
            InteractionUnreachable::RetypedSegmentMissing);
  EXPECT_EQ(retyped.sent, "aiueo_>>~~~~~ai_");

  ScriptedSession none(Candidates{});
  EXPECT_EQ(RunInteractionPolicy(TwoSegments(), none).unreachable,
            InteractionUnreachable::NoCandidates);
  EXPECT_EQ(none.sent, "aiueo_");
}

TEST(InteractionPolicyTest, LimitsMovesResizesAndPartialCommitsOnly) {
  const auto listed_at = [](size_t index) {
    std::vector<std::string> list(index, "x");
    list.push_back("愛上尾");
    return Candidates{{"あいうえお", list}};
  };
  ScriptedSession below(listed_at(29));
  EXPECT_EQ(RunInteractionPolicy(TwoSegments(), below).unreachable, InteractionUnreachable::None);
  // The Enter that is left is not counted, but the 30th key ended the sentence.
  ScriptedSession at(listed_at(30));
  const auto stopped = RunInteractionPolicy(TwoSegments(), at);
  EXPECT_EQ(stopped.unreachable, InteractionUnreachable::KeyLimit);
  EXPECT_EQ(stopped.counts, Counts(30, 0, 0, 0, 0));
  EXPECT_EQ(at.sent.back(), 'v');

  // 40 deletions and more retyped keys do not reach the limit: only the two
  // Shift+Right count towards it.
  const std::string tail(38, 'u');
  std::string tail_reading;
  for (size_t i = 0; i < tail.size(); ++i) tail_reading += "う";
  const auto long_case = Sentence({{"ai", "あい", "愛"}, {tail, tail_reading, "鵜"}});
  ScriptedSession retyped({{"あい" + tail_reading, {"x"}}, {"あい", {"藍"}}});
  const auto outcome = RunInteractionPolicy(long_case, retyped);
  EXPECT_EQ(outcome.unreachable, InteractionUnreachable::RetypedSegmentMissing);
  EXPECT_EQ(outcome.counts, Counts(0, 2, 0, 40, 3));
}

std::string FailureKind(const InteractionCase& item, ScriptedSession& session) {
  try {
    RunInteractionPolicy(item, session);
  } catch (const InteractionFailure& failure) {
    return failure.kind();
  }
  return "";
}

TEST(InteractionPolicyTest, FailsInsteadOfCountingWrongDataAsUnreachable) {
  const Candidates whole = {{"あいうえお", {"愛上尾"}}};
  ScriptedSession reading(whole);
  auto wrong = TwoSegments();
  wrong.segments[1].reading = "うえを";
  EXPECT_EQ(FailureKind(wrong, reading), "reading_mismatch");

  // The reading matches as a whole, but the keys of the first segment alone do
  // not make its reading, which only step 4 sees.
  ScriptedSession boundary({{"あいうえお", {"x"}}, {"あい", {"藍"}}});
  const auto shifted = Sentence({{"aiu", "あい", "愛"}, {"eo", "うえお", "上尾"}});
  EXPECT_EQ(FailureKind(shifted, boundary), "reading_mismatch");

  ScriptedSession committed(whole);
  committed.committed_suffix = "お";
  EXPECT_EQ(FailureKind(TwoSegments(), committed), "committed_text_mismatch");
}

TEST(InteractionPolicyTest, MeasuresLostAndDoubledCharacters) {
  const auto loss = [](const char* committed) { return MeasureTextLoss("あいうえお", committed); };
  EXPECT_EQ(loss("あいうえお"), (InteractionTextLoss{0, 0}));
  EXPECT_EQ(loss("あいえお"), (InteractionTextLoss{1, 0}));
  EXPECT_EQ(loss("あいいうえお"), (InteractionTextLoss{0, 1}));
  // One replaced character, and two neighbours swapped.
  EXPECT_EQ(loss("あいかえお"), (InteractionTextLoss{1, 1}));
  EXPECT_EQ(loss("あういえお"), (InteractionTextLoss{1, 1}));
  EXPECT_EQ(loss(""), (InteractionTextLoss{5, 0}));
}

TEST(InteractionPolicyTest, TakesTheMeanOfTheMiddleValues) {
  EXPECT_EQ(InteractionMedian({}), 0.0);
  EXPECT_EQ(InteractionMedian({3, 0, 1}), 1.0);
  EXPECT_EQ(InteractionMedian({4, 0, 1, 2}), 1.5);
}

}  // namespace
