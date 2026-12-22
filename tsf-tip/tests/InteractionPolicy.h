#pragma once

// The operation policy v1 of docs/conversion-quality-benchmark-spec.md section
// 16.5: which keys an operation test sends for one sentence, and how they are
// counted. It knows neither the TIP nor the Host; ConversionSession is the
// typing surface it drives, so the unit tests give it a scripted one.

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "azookey/core/Utf8.h"

namespace azookey::tsf::test {

inline constexpr std::string_view kInteractionPolicyVersion = "v1";
// The sum of candidate moves, resizes and partial commits that ends a sentence.
inline constexpr int kInteractionKeyLimit = 30;

// One expected segment, and one line of the operation data (section 16.5).
struct InteractionSegment {
  std::string keys;
  std::string reading;
  std::string surface;
};

struct InteractionCase {
  std::string id;
  std::vector<std::string> category;
  std::string left_context;
  std::vector<InteractionSegment> segments;
};

inline std::string JoinSegments(const std::vector<InteractionSegment>& segments,
                                std::string InteractionSegment::*field, size_t first = 0) {
  std::string joined;
  for (size_t i = first; i < segments.size(); ++i) joined += segments[i].*field;
  return joined;
}

inline std::vector<char32_t> InteractionCodePoints(std::string_view text) {
  std::vector<char32_t> points;
  for (size_t offset = 0; offset < text.size();) {
    char32_t point = 0;
    if (!core::DecodeNextUtf8(text, offset, point))
      throw std::invalid_argument("the text is not valid UTF-8");
    points.push_back(point);
  }
  return points;
}

// The keys a sentence was corrected with, as sent.
struct InteractionCounts {
  int candidate_moves{0};
  int resizes{0};
  int partial_commits{0};
  int deletions{0};
  int retypes{0};

  int Limited() const { return candidate_moves + resizes + partial_commits; }
  int Total() const { return Limited() + deletions + retypes; }
  bool operator==(const InteractionCounts&) const = default;
};

enum class InteractionUnreachable {
  None,
  LastSegmentMissing,     // Step 2, with one expected segment left.
  RetypedSegmentMissing,  // Step 4.
  KeyLimit,               // kInteractionKeyLimit.
  NoCandidates,           // The Host answered a whole reading with no candidate.
};

inline std::string_view InteractionUnreachableName(InteractionUnreachable reason) {
  switch (reason) {
    case InteractionUnreachable::None:
      return "none";
    case InteractionUnreachable::LastSegmentMissing:
      return "last_segment_missing";
    case InteractionUnreachable::RetypedSegmentMissing:
      return "retyped_segment_missing";
    case InteractionUnreachable::KeyLimit:
      return "key_limit";
    case InteractionUnreachable::NoCandidates:
      return "no_candidates";
  }
  return "none";
}

struct InteractionOutcome {
  InteractionCounts counts;
  InteractionUnreachable unreachable{InteractionUnreachable::None};
};

// The sentence could not be measured: wrong data, or a TIP or a Host that did
// not behave as the policy needs. Never counted as unreachable.
class InteractionFailure : public std::runtime_error {
 public:
  InteractionFailure(std::string kind, const std::string& detail)
      : std::runtime_error(detail), kind_(std::move(kind)) {}
  const std::string& kind() const { return kind_; }

 private:
  std::string kind_;
};

enum class InteractionKey { Space, Down, Enter, ShiftLeft, ShiftRight, Backspace };

class ConversionSession {
 public:
  virtual ~ConversionSession() = default;
  // One character of InteractionSegment::keys.
  virtual void Type(char key) = 0;
  virtual void Press(InteractionKey key) = 0;
  // Waits for the candidates of `reading`, which the last keys asked for. Empty
  // when the Host answered without a candidate; any other lack is a failure.
  virtual std::vector<std::string> AwaitCandidates(const std::string& reading) = 0;
  // The whole reading not committed yet, empty without a composition.
  virtual std::string Reading() = 0;
  virtual std::string SelectedSurface() = 0;
  // Everything the session has committed.
  virtual std::string Committed() = 0;
};

namespace detail {

class InteractionPolicyRun {
 public:
  InteractionPolicyRun(const InteractionCase& item, ConversionSession& session)
      : segments_(item.segments), session_(session) {}

  InteractionOutcome Run() {
    if (segments_.empty()) throw InteractionFailure("data", "the sentence has no segment");
    // Step 1. These keys are not counted.
    TypeSegments(0, segments_.size(), nullptr);
    session_.Press(InteractionKey::Space);
    ExpectReading(Pending(&InteractionSegment::reading), "reading_mismatch");
    try {
      while (next_ < segments_.size()) Step();
    } catch (const Stop& stop) {
      outcome_.unreachable = stop.reason;
      return outcome_;
    }
    const std::string expected = JoinSegments(segments_, &InteractionSegment::surface);
    if (const std::string committed = session_.Committed(); committed != expected)
      throw InteractionFailure("committed_text_mismatch",
                               "expected \"" + expected + "\", committed \"" + committed + "\"");
    return outcome_;
  }

 private:
  struct Stop {
    InteractionUnreachable reason;
  };

  std::string Pending(std::string InteractionSegment::*field) const {
    return JoinSegments(segments_, field, next_);
  }

  // Steps 2 to 4 for the readings not committed yet, whose window is open or on
  // its way.
  void Step() {
    const auto whole = session_.AwaitCandidates(Pending(&InteractionSegment::reading));
    if (whole.empty()) throw Stop{InteractionUnreachable::NoCandidates};
    if (const auto index = Find(whole, Pending(&InteractionSegment::surface))) {
      MoveTo(*index, Pending(&InteractionSegment::surface), &InteractionCounts::candidate_moves);
      session_.Press(InteractionKey::Enter);
      next_ = segments_.size();
      return;
    }
    if (next_ + 1 == segments_.size()) throw Stop{InteractionUnreachable::LastSegmentMissing};

    const InteractionSegment& segment = segments_[next_];
    Resize();
    const auto first = session_.AwaitCandidates(segment.reading);
    if (const auto index = Find(first, segment.surface)) {
      MoveTo(*index, segment.surface, &InteractionCounts::candidate_moves);
      Send(InteractionKey::Enter, &InteractionCounts::partial_commits);
      ++next_;
      ExpectReading(Pending(&InteractionSegment::reading), "remaining_reading_mismatch");
      return;
    }
    Retype();
  }

  // Step 3: from the whole reading (e = n), Shift+Left shortens the first
  // segment by one code point and Shift+Right grows it from the first one.
  void Resize() {
    const size_t target = InteractionCodePoints(segments_[next_].reading).size();
    const size_t whole = InteractionCodePoints(Pending(&InteractionSegment::reading)).size();
    if (target == 0 || target >= whole)
      throw InteractionFailure("data", "an expected segment has no reading");
    const bool left = whole - target <= target;
    for (size_t sent = 0; sent < (left ? whole - target : target); ++sent)
      Send(left ? InteractionKey::ShiftLeft : InteractionKey::ShiftRight,
           &InteractionCounts::resizes);
  }

  // Step 4.
  void Retype() {
    // One Backspace removes one unit of the reading, so more than the reading
    // holds means the TIP does not empty it.
    const size_t limit = InteractionCodePoints(session_.Reading()).size();
    for (size_t sent = 0; !session_.Reading().empty(); ++sent) {
      if (sent == limit)
        throw InteractionFailure("backspace_limit", "Backspace did not empty the reading");
      Send(InteractionKey::Backspace, &InteractionCounts::deletions);
    }
    const InteractionSegment& segment = segments_[next_];
    TypeSegments(next_, next_ + 1, &InteractionCounts::retypes);
    Send(InteractionKey::Space, &InteractionCounts::retypes);
    ExpectReading(segment.reading, "reading_mismatch");
    const auto candidates = session_.AwaitCandidates(segment.reading);
    if (candidates.empty()) throw Stop{InteractionUnreachable::NoCandidates};
    const auto index = Find(candidates, segment.surface);
    if (!index) throw Stop{InteractionUnreachable::RetypedSegmentMissing};
    MoveTo(*index, segment.surface, &InteractionCounts::retypes);
    Send(InteractionKey::Enter, &InteractionCounts::retypes);
    ++next_;
    TypeSegments(next_, segments_.size(), &InteractionCounts::retypes);
    Send(InteractionKey::Space, &InteractionCounts::retypes);
    ExpectReading(Pending(&InteractionSegment::reading), "reading_mismatch");
  }

  // The first position, when the same surface is listed more than once.
  static std::optional<size_t> Find(const std::vector<std::string>& candidates,
                                    const std::string& surface) {
    const auto found = std::find(candidates.begin(), candidates.end(), surface);
    if (found == candidates.end()) return std::nullopt;
    return static_cast<size_t>(found - candidates.begin());
  }

  // The window opens on its first candidate.
  void MoveTo(size_t index, const std::string& surface, int InteractionCounts::*count) {
    for (size_t sent = 0; sent < index; ++sent) Send(InteractionKey::Down, count);
    if (const std::string selected = session_.SelectedSurface(); selected != surface)
      throw InteractionFailure("selection_mismatch",
                               "expected \"" + surface + "\", selected \"" + selected + "\"");
  }

  void TypeSegments(size_t first, size_t last, int InteractionCounts::*count) {
    for (size_t i = first; i < last; ++i) {
      for (const char key : segments_[i].keys) {
        if (count) ++(outcome_.counts.*count);
        session_.Type(key);
      }
    }
  }

  // Counts a key and sends it. The limit ends the sentence at once, even when
  // only an Enter that is not counted is left.
  void Send(InteractionKey key, int InteractionCounts::*count) {
    ++(outcome_.counts.*count);
    session_.Press(key);
    if (outcome_.counts.Limited() >= kInteractionKeyLimit)
      throw Stop{InteractionUnreachable::KeyLimit};
  }

  void ExpectReading(const std::string& expected, const char* kind) {
    if (const std::string actual = session_.Reading(); actual != expected)
      throw InteractionFailure(kind,
                               "expected \"" + expected + "\", the TIP made \"" + actual + "\"");
  }

  const std::vector<InteractionSegment>& segments_;
  ConversionSession& session_;
  InteractionOutcome outcome_;
  size_t next_{0};
};

}  // namespace detail

inline InteractionOutcome RunInteractionPolicy(const InteractionCase& item,
                                               ConversionSession& session) {
  return detail::InteractionPolicyRun(item, session).Run();
}

// Section 16.5: the characters lost and doubled between the reading of a
// sentence and what an unconverted commit left, from their longest common
// subsequence. A replaced character is one of each.
struct InteractionTextLoss {
  size_t missing{0};
  size_t duplicated{0};
  bool operator==(const InteractionTextLoss&) const = default;
};

inline InteractionTextLoss MeasureTextLoss(std::string_view reading, std::string_view committed) {
  const auto expected = InteractionCodePoints(reading);
  const auto actual = InteractionCodePoints(committed);
  std::vector<size_t> row(actual.size() + 1, 0);
  for (const char32_t point : expected) {
    size_t diagonal = 0;
    for (size_t j = 0; j < actual.size(); ++j) {
      const size_t above = row[j + 1];
      row[j + 1] = point == actual[j] ? diagonal + 1 : (std::max)(above, row[j]);
      diagonal = above;
    }
  }
  return {expected.size() - row.back(), actual.size() - row.back()};
}

// The mean of the two middle values for an even count, 0 without a value.
inline double InteractionMedian(std::vector<int> values) {
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  const size_t middle = values.size() / 2;
  if (values.size() % 2 == 1) return values[middle];
  return (values[middle - 1] + values[middle]) / 2.0;
}

}  // namespace azookey::tsf::test
