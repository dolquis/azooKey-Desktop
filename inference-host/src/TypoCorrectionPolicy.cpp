#include "azookey/host/TypoCorrectionPolicy.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <new>
#include <string>
#include <system_error>
#include <utility>

#include "azookey/learning/TypoPattern.h"

namespace azookey::host {

namespace {

learning::TypoEditKind ToTypoEditKind(correction::CorrectionEditKind kind) {
  switch (kind) {
    case correction::CorrectionEditKind::Insertion:
      return learning::TypoEditKind::Insertion;
    case correction::CorrectionEditKind::Deletion:
      return learning::TypoEditKind::Deletion;
    case correction::CorrectionEditKind::Transposition:
      return learning::TypoEditKind::Transposition;
    case correction::CorrectionEditKind::Substitution:
      break;
  }
  return learning::TypoEditKind::Substitution;
}

std::optional<std::string> AbstractEdits(const std::vector<correction::CorrectionEdit>& edits) {
  std::vector<learning::TypoEdit> typo_edits;
  typo_edits.reserve(edits.size());
  for (const auto& edit : edits)
    typo_edits.push_back({ToTypoEditKind(edit.kind), edit.first, edit.second, edit.previous});
  return learning::AbstractTypoEdits(typo_edits);
}

std::string PatternKey(std::string_view typo_type, std::string_view observed,
                       std::string_view intended) {
  // Neither a typo_type nor a section 12.12.1 pattern holds a tab.
  std::string key(typo_type);
  key.append(1, '\t').append(observed).append(1, '\t').append(intended);
  return key;
}

std::string PatternKey(const learning::TypoPatternRecord& row) {
  return PatternKey(row.typo_type, row.observed_pattern, row.intended_pattern);
}

std::string ReadingPairKey(std::string_view observed_reading, std::string_view corrected_reading) {
  // The store takes no reading with a control character.
  std::string key(observed_reading);
  key.append(1, '\t').append(corrected_reading);
  return key;
}

uint32_t SaturatingAdd(uint32_t a, uint32_t b) {
  return b > (std::numeric_limits<uint32_t>::max)() - a ? (std::numeric_limits<uint32_t>::max)()
                                                        : a + b;
}

// A pair without an accept or a reject says nothing, so it is left out.
void AddPair(PartitionedMap<std::string, TypoPatternHistory>::Edit& edit,
             const learning::TypoEventReadingPair& pair) {
  if (pair.accept_count == 0 && pair.reject_count == 0) return;
  const auto key = ReadingPairKey(pair.observed_reading, pair.corrected_reading);
  auto& row = edit.PartFor(key)[key];
  row.accept_count = SaturatingAdd(row.accept_count, pair.accept_count);
  row.reject_count = SaturatingAdd(row.reject_count, pair.reject_count);
}

// Section 12.10 net_reject.
uint32_t NetReject(const TypoHypothesisEvidence& evidence) {
  if (!evidence.pattern) return 0;
  const auto& pattern = *evidence.pattern;
  return pattern.reject_count > pattern.accept_count ? pattern.reject_count - pattern.accept_count
                                                     : 0;
}

}  // namespace

TypoCorrectionMode ParseTypoCorrectionMode(std::string_view mode) {
  if (mode == "off") return TypoCorrectionMode::Off;
  if (mode == "rank") return TypoCorrectionMode::Rank;
  if (mode == "aggressive" || mode == "auto_replace") return TypoCorrectionMode::Aggressive;
  return TypoCorrectionMode::Suggest;
}

bool TypoCorrectionActivates(const TypoActivationInput& input) {
  // No candidate, or r1 <= 0: weak, without dividing by r1.
  if (!input.top1_score || !std::isfinite(*input.top1_score) || *input.top1_score <= 0.0)
    return true;
  const double r2 = input.top2_score && std::isfinite(*input.top2_score) ? *input.top2_score : 0.0;
  const double s2 = std::clamp(r2 / *input.top1_score, 0.0, 1.0);
  const bool weak = input.dictionary_best < kTypoWeakScore;
  const bool small_gap = (1.0 - s2) < kTypoSmallGap;
  const bool no_dict = input.dictionary_best == 0.0;
  return weak || small_gap || no_dict;
}

double TypoDictionaryHitScore(double word_score) {
  if (!std::isfinite(word_score)) return 0.0;
  return std::clamp(word_score / kTypoDictionaryFullScore, 0.0, 1.0);
}

double TypoReadingSimilarity(size_t edit_distance, size_t observed_codepoints,
                             size_t corrected_codepoints) {
  const size_t longer = (std::max)(observed_codepoints, corrected_codepoints);
  if (longer == 0) return 0.0;
  return std::clamp(1.0 - static_cast<double>(edit_distance) / static_cast<double>(longer), 0.0,
                    1.0);
}

bool IsStrongTypoPattern(const TypoHypothesisEvidence& evidence, const TypoGuards& guards) {
  return evidence.pattern && evidence.pattern->accept_count >= guards.min_count &&
         evidence.confidence >= guards.min_confidence_for_ranking;
}

namespace {
double TypoScoreWith(const TypoHypothesisEvidence& evidence, double confidence,
                     double top1_strength, const TypoGuards& guards) {
  double penalty = NetReject(evidence) >= 1 ? kTypoRejectPenalty : 0.0;
  penalty += kTypoStrongTop1Penalty * (std::max)(0.0, top1_strength - kTypoStrongTop1);
  penalty += kTypoLowConfidencePenalty *
             (std::max)(0.0, guards.min_confidence_for_ranking - evidence.confidence);
  const double score =
      confidence * evidence.dictionary_hit_score * evidence.reading_similarity - penalty;
  return std::clamp(score, 0.0, 1.0);
}
}  // namespace

double TypoScore(const TypoHypothesisEvidence& evidence, double top1_strength,
                 const TypoGuards& guards) {
  return TypoScoreWith(evidence, evidence.app_confidence.value_or(evidence.confidence),
                       top1_strength, guards);
}

bool TypoReadingPairAccepted(uint32_t accept_count, uint32_t reject_count) {
  return accept_count >= kTypoLeadPairMinAccepts && accept_count >= reject_count;
}

bool TypoHypothesisMayLead(const TypoHypothesisEvidence& evidence, double top1_strength,
                           const TypoGuards& guards) {
  return IsStrongTypoPattern(evidence, guards) &&
         evidence.confidence >= guards.min_confidence_for_top_candidate &&
         NetReject(evidence) == 0 && top1_strength < kTypoStrongTop1 &&
         evidence.reading_pair_accepted;
}

namespace {
// Best typo_score first, the given order on a tie; `app_bonus` false leaves app_confidence out.
std::vector<size_t> TypoScoreOrder(const std::vector<TypoHypothesisWord>& words,
                                   double top1_strength, const TypoGuards& guards,
                                   bool app_bonus = true) {
  std::vector<std::pair<double, size_t>> scored;
  scored.reserve(words.size());
  for (size_t i = 0; i < words.size(); ++i) {
    const auto& evidence = words[i].evidence;
    scored.emplace_back(app_bonus
                            ? TypoScore(evidence, top1_strength, guards)
                            : TypoScoreWith(evidence, evidence.confidence, top1_strength, guards),
                        i);
  }
  std::stable_sort(scored.begin(), scored.end(),
                   [](const auto& a, const auto& b) { return a.first > b.first; });
  std::vector<size_t> order;
  order.reserve(scored.size());
  for (const auto& [score, index] : scored) order.push_back(index);
  return order;
}

bool PlacesTypoHypothesisWords(const std::vector<core::Candidate>& candidates,
                               const std::vector<TypoHypothesisWord>& words,
                               TypoCorrectionMode mode, size_t max_words, bool suggestions_only) {
  return max_words != 0 && !words.empty() && !(suggestions_only && candidates.empty()) &&
         (mode == TypoCorrectionMode::Rank || mode == TypoCorrectionMode::Aggressive);
}

// Section 12.11: the word that goes first under aggressive. It is the first that may lead among
// the words a frame of `max_words` takes in the typo_score order without the app bonus, so the
// bonus neither makes a word lead nor changes which one does.
std::optional<size_t> TypoHypothesisLead(const std::vector<core::Candidate>& candidates,
                                         const std::vector<TypoHypothesisWord>& words,
                                         TypoCorrectionMode mode, double top1_strength,
                                         const TypoGuards& guards, size_t max_words,
                                         bool suggestions_only) {
  if (suggestions_only || mode != TypoCorrectionMode::Aggressive) return std::nullopt;
  std::vector<std::string> frame;
  for (const auto index : TypoScoreOrder(words, top1_strength, guards, false)) {
    if (frame.size() == max_words) break;
    const auto& surface = words[index].candidate.surface;
    if (std::any_of(candidates.begin(), candidates.end(),
                    [&](const core::Candidate& c) { return c.surface == surface; }) ||
        std::find(frame.begin(), frame.end(), surface) != frame.end())
      continue;
    if (TypoHypothesisMayLead(words[index].evidence, top1_strength, guards)) return index;
    frame.push_back(surface);
  }
  return std::nullopt;
}
}  // namespace

std::optional<size_t> PlaceTypoHypothesisWords(std::vector<core::Candidate>& candidates,
                                               std::vector<TypoHypothesisWord> words,
                                               TypoCorrectionMode mode, double top1_strength,
                                               const TypoGuards& guards, size_t max_words,
                                               bool suggestions_only, bool* placed_lead,
                                               const std::vector<size_t>* order) {
  if (placed_lead) *placed_lead = false;
  if (!PlacesTypoHypothesisWords(candidates, words, mode, max_words, suggestions_only))
    return std::nullopt;
  const auto by_score =
      order ? std::vector<size_t>{} : TypoScoreOrder(words, top1_strength, guards);
  const auto& sequence = order ? *order : by_score;

  std::vector<core::Candidate> frame;
  std::vector<bool> taken(words.size(), false);
  std::optional<core::Candidate> lead;
  if (const auto index = TypoHypothesisLead(candidates, words, mode, top1_strength, guards,
                                            max_words, suggestions_only)) {
    lead = std::move(words[*index].candidate);
    taken[*index] = true;
  }
  const auto shown = [&](const std::string& surface) {
    const auto same = [&](const core::Candidate& c) { return c.surface == surface; };
    return std::any_of(candidates.begin(), candidates.end(), same) ||
           std::any_of(frame.begin(), frame.end(), same) || (lead && same(*lead));
  };
  for (const auto index : sequence) {
    if (frame.size() + (lead ? 1 : 0) == max_words) break;
    if (index >= words.size() || taken[index]) continue;
    taken[index] = true;
    auto& word = words[index];
    if (shown(word.candidate.surface)) continue;
    if (suggestions_only || !IsStrongTypoPattern(word.evidence, guards))
      word.candidate.description = "もしかして: " + word.candidate.reading;
    frame.push_back(std::move(word.candidate));
  }

  if (lead) {
    if (placed_lead) *placed_lead = true;
    if (!candidates.empty()) lead->score = candidates.front().score;
    candidates.insert(candidates.begin(), std::move(*lead));
  }
  // After the first candidate of the conversion, which a lead moved to the second place.
  const size_t at = (std::min)(candidates.size(), static_cast<size_t>(lead ? 2 : 1));
  if (at > 0)
    for (auto& word : frame) word.score = candidates[at - 1].score;
  const bool placed = !frame.empty();
  candidates.insert(candidates.begin() + static_cast<std::ptrdiff_t>(at),
                    std::make_move_iterator(frame.begin()), std::make_move_iterator(frame.end()));
  return placed ? std::optional<size_t>(at) : std::nullopt;
}

TypoHypothesisNllPlan PlanTypoHypothesisNll(const std::vector<core::Candidate>& candidates,
                                            const std::vector<TypoHypothesisWord>& words,
                                            TypoCorrectionMode mode, double top1_strength,
                                            const TypoGuards& guards, size_t max_words,
                                            bool suggestions_only, size_t top_n) {
  TypoHypothesisNllPlan plan;
  if (!PlacesTypoHypothesisWords(candidates, words, mode, max_words, suggestions_only)) return plan;
  plan.order = TypoScoreOrder(words, top1_strength, guards);
  const bool may_lead = !suggestions_only && mode == TypoCorrectionMode::Aggressive;
  const auto in_candidates = [&](const std::string& surface) {
    return std::any_of(candidates.begin(), candidates.end(),
                       [&](const core::Candidate& c) { return c.surface == surface; });
  };
  plan.lead = TypoHypothesisLead(candidates, words, mode, top1_strength, guards, max_words,
                                 suggestions_only);
  std::vector<std::string> seen;
  if (plan.lead) seen.push_back(words[*plan.lead].candidate.surface);
  for (const auto index : plan.order) {
    if (plan.lead && index == *plan.lead) continue;
    const auto& word = words[index];
    if (in_candidates(word.candidate.surface) ||
        std::find(seen.begin(), seen.end(), word.candidate.surface) != seen.end())
      continue;
    seen.push_back(word.candidate.surface);
    // The app bonus may have brought a word that may lead into the frame, where it stays.
    if (may_lead && !plan.lead && seen.size() > max_words &&
        TypoHypothesisMayLead(word.evidence, top1_strength, guards))
      continue;
    plan.eligible.push_back(index);
    if (plan.targets.size() < top_n) plan.targets.push_back(index);
  }
  return plan;
}

std::optional<std::vector<size_t>> ReorderTypoHypothesisTargets(const TypoHypothesisNllPlan& plan,
                                                                const std::vector<double>& nll) {
  if (nll.size() != plan.targets.size() ||
      std::none_of(nll.begin(), nll.end(), [](double value) { return std::isfinite(value); }))
    return std::nullopt;
  std::vector<size_t> positions(plan.targets.size());
  for (size_t i = 0; i < positions.size(); ++i) positions[i] = i;
  std::stable_sort(positions.begin(), positions.end(), [&](size_t a, size_t b) {
    const bool finite_a = std::isfinite(nll[a]);
    const bool finite_b = std::isfinite(nll[b]);
    if (finite_a != finite_b) return finite_a;
    return finite_a && nll[a] < nll[b];
  });
  std::vector<size_t> reordered;
  reordered.reserve(positions.size());
  for (const auto position : positions) reordered.push_back(plan.targets[position]);
  return reordered;
}

std::vector<size_t> TypoHypothesisNllOrder(const TypoHypothesisNllPlan& plan,
                                           const std::vector<size_t>& reordered) {
  std::vector<size_t> order;
  order.reserve(plan.order.size());
  if (plan.lead) order.push_back(*plan.lead);
  order.insert(order.end(), reordered.begin(), reordered.end());
  for (const auto index : plan.order)
    if (std::find(order.begin(), order.end(), index) == order.end()) order.push_back(index);
  return order;
}

std::optional<TypoPatternPair> AbstractCorrectionEdits(
    const std::vector<correction::CorrectionEdit>& edits) {
  auto observed = AbstractEdits(edits);
  auto intended = AbstractEdits(correction::InvertEdits(edits));
  if (!observed || !intended) return std::nullopt;
  return TypoPatternPair{std::move(*observed), std::move(*intended)};
}

struct TypoPatternIndex::Edit {
  explicit Edit(const TypoPatternIndex& from) : by_key(from.by_key_), by_id(from.by_id_) {}
  void Put(const std::string& key, const EntryPtr& entry) {
    by_key.PartFor(key).insert_or_assign(key, entry);
    for (const auto& row : entry->rows) by_id.PartFor(row.id).insert_or_assign(row.id, entry);
  }

  PartitionedMap<std::string, EntryPtr>::Edit by_key;
  PartitionedMap<int64_t, EntryPtr>::Edit by_id;
};

TypoPatternIndex::EntryPtr TypoPatternIndex::MakeEntry(
    std::vector<learning::TypoPatternRecord> rows) {
  auto entry = std::make_shared<Entry>();
  entry->rows = std::move(rows);
  std::sort(entry->rows.begin(), entry->rows.end(),
            [](const auto& a, const auto& b) { return a.id < b.id; });
  if (entry->rows.size() > 1) {
    auto& together = entry->together.emplace(entry->rows[0]);
    for (size_t i = 1; i < entry->rows.size(); ++i) {
      const auto& row = entry->rows[i];
      together.accept_count = SaturatingAdd(together.accept_count, row.accept_count);
      together.reject_count = SaturatingAdd(together.reject_count, row.reject_count);
      if (row.last_used_at &&
          (!together.last_used_at || *row.last_used_at > *together.last_used_at))
        together.last_used_at = row.last_used_at;
    }
  }
  return entry;
}

TypoPatternIndex::TypoPatternIndex(const std::vector<learning::TypoPatternRecord>& patterns) {
  std::map<std::string, std::vector<learning::TypoPatternRecord>> rows_by_key;
  for (const auto& pattern : patterns) rows_by_key[PatternKey(pattern)].push_back(pattern);
  Edit edit(*this);
  for (auto& [key, rows] : rows_by_key) {
    const auto entry = MakeEntry(std::move(rows));
    edit.Put(key, entry);
    max_accept_count_ = (std::max)(max_accept_count_, entry->record().accept_count);
  }
  by_key_ = edit.by_key.Take();
  by_id_ = edit.by_id.Take();
}

std::shared_ptr<const TypoPatternIndex> TypoPatternIndex::Next(Edit& edit,
                                                               uint32_t max_accept_count,
                                                               bool max_may_drop) const {
  auto next = std::make_shared<TypoPatternIndex>(*this);
  next->by_key_ = edit.by_key.Take();
  next->by_id_ = edit.by_id.Take();
  next->max_accept_count_ = max_accept_count;
  if (max_may_drop) {
    // No count is above max_accept_count, so the first that reaches it ends the search.
    uint32_t highest = 0;
    next->by_key_.VisitValues([&](const EntryPtr& entry) {
      highest = (std::max)(highest, entry->record().accept_count);
      return highest < max_accept_count;
    });
    next->max_accept_count_ = highest;
  }
  return next;
}

std::shared_ptr<const TypoPatternIndex> TypoPatternIndex::WithRow(
    const learning::TypoPatternRecord& row) const {
  const auto key = PatternKey(row);
  const auto* const known = by_key_.Find(key);
  const auto* const holder = by_id_.Find(row.id);
  if (holder && (!known || *holder != *known)) return nullptr;  // The id moved to another key.
  auto rows = known ? (*known)->rows : std::vector<learning::TypoPatternRecord>{};
  std::erase_if(rows, [&](const auto& other) { return other.id == row.id; });
  rows.push_back(row);
  const auto entry = MakeEntry(std::move(rows));
  Edit edit(*this);
  edit.Put(key, entry);
  const auto accepts = entry->record().accept_count;
  return Next(edit, (std::max)(max_accept_count_, accepts),
              known && (*known)->record().accept_count > accepts);
}

std::shared_ptr<const TypoPatternIndex> TypoPatternIndex::WithoutRows(
    const std::vector<int64_t>& ids) const {
  Edit edit(*this);
  for (const auto id : ids) {
    const auto* const holder = edit.by_id.Find(id);
    if (!holder) return nullptr;
    auto rows = (*holder)->rows;
    const auto key = PatternKey(rows[0]);
    std::erase_if(rows, [&](const auto& row) { return row.id == id; });
    edit.by_id.PartFor(id).erase(id);
    if (rows.empty())
      edit.by_key.PartFor(key).erase(key);
    else
      edit.Put(key, MakeEntry(std::move(rows)));
  }
  return Next(edit, max_accept_count_, true);
}

const learning::TypoPatternRecord* TypoPatternIndex::Find(std::string_view typo_type,
                                                          const TypoPatternPair& patterns) const {
  const auto* const entry =
      by_key_.Find(PatternKey(typo_type, patterns.observed, patterns.intended));
  return entry ? &(*entry)->record() : nullptr;
}

const TypoPatternIndex::Entry* TypoPatternIndex::EntryById(std::string_view pattern_id) const {
  int64_t id = 0;
  const auto* const end = pattern_id.data() + pattern_id.size();
  const auto parsed = std::from_chars(pattern_id.data(), end, id);
  if (parsed.ec != std::errc{} || parsed.ptr != end) return nullptr;
  const auto* const entry = by_id_.Find(id);
  return entry && (*entry)->record().id == id ? entry->get() : nullptr;
}

const learning::TypoPatternRecord* TypoPatternIndex::FindById(std::string_view pattern_id) const {
  const auto* const entry = EntryById(pattern_id);
  return entry ? &entry->record() : nullptr;
}

std::vector<int64_t> TypoPatternIndex::RowIds(std::string_view pattern_id) const {
  std::vector<int64_t> ids;
  if (const auto* const entry = EntryById(pattern_id))
    for (const auto& row : entry->rows) ids.push_back(row.id);
  return ids;
}

TypoReadingPairHistory::TypoReadingPairHistory(
    const std::vector<learning::TypoEventReadingPair>& pairs) {
  PartitionedMap<std::string, TypoPatternHistory>::Edit edit(by_readings_);
  for (const auto& pair : pairs) AddPair(edit, pair);
  by_readings_ = edit.Take();
}

std::shared_ptr<const TypoReadingPairHistory> TypoReadingPairHistory::With(
    const std::vector<learning::TypoEventReadingPair>& added,
    const std::vector<learning::TypoEventReadingPair>& removed) const {
  PartitionedMap<std::string, TypoPatternHistory>::Edit edit(by_readings_);
  for (const auto& pair : added) AddPair(edit, pair);
  for (const auto& pair : removed) {
    if (pair.accept_count == 0 && pair.reject_count == 0) continue;
    const auto key = ReadingPairKey(pair.observed_reading, pair.corrected_reading);
    const auto* const known = edit.Find(key);
    // A saturated count no longer tells how many events it stands for.
    constexpr auto kSaturated = (std::numeric_limits<uint32_t>::max)();
    if (!known || known->accept_count < pair.accept_count ||
        known->reject_count < pair.reject_count || known->accept_count == kSaturated ||
        known->reject_count == kSaturated)
      return nullptr;
    auto& part = edit.PartFor(key);
    const auto at = part.find(key);
    at->second.accept_count -= pair.accept_count;
    at->second.reject_count -= pair.reject_count;
    if (at->second.accept_count == 0 && at->second.reject_count == 0) part.erase(at);
  }
  auto next = std::make_shared<TypoReadingPairHistory>(*this);
  next->by_readings_ = edit.Take();
  return next;
}

const TypoPatternHistory* TypoReadingPairHistory::Find(std::string_view observed_reading,
                                                       std::string_view corrected_reading) const {
  return by_readings_.Find(ReadingPairKey(observed_reading, corrected_reading));
}

bool TypoReadingPairHistory::Accepted(std::string_view observed_reading,
                                      std::string_view corrected_reading) const {
  const auto* const known = Find(observed_reading, corrected_reading);
  return known && TypoReadingPairAccepted(known->accept_count, known->reject_count);
}

TypoPatternAppHistory::TypoPatternAppHistory(
    const std::vector<learning::TypoPatternAppAccepts>& accepts) {
  PartitionedMap<int64_t, Apps>::Edit edit(by_pattern_);
  for (const auto& row : accepts) {
    auto& count = edit.PartFor(row.pattern_id)[row.pattern_id][row.app_name];
    count = SaturatingAdd(count, row.accept_count);
  }
  by_pattern_ = edit.Take();
}

std::shared_ptr<const TypoPatternAppHistory> TypoPatternAppHistory::With(
    const std::vector<learning::TypoPatternAppAccepts>& added,
    const std::vector<learning::TypoPatternAppAccepts>& removed) const {
  PartitionedMap<int64_t, Apps>::Edit edit(by_pattern_);
  for (const auto& row : added) {
    auto& count = edit.PartFor(row.pattern_id)[row.pattern_id][row.app_name];
    count = SaturatingAdd(count, row.accept_count);
  }
  for (const auto& row : removed) {
    const auto* const known = edit.Find(row.pattern_id);
    if (!known) return nullptr;
    const auto counted = known->find(row.app_name);
    // A saturated count no longer tells how many events it stands for.
    if (counted == known->end() || counted->second < row.accept_count ||
        counted->second == (std::numeric_limits<uint32_t>::max)())
      return nullptr;
    auto& part = edit.PartFor(row.pattern_id);
    const auto at = part.find(row.pattern_id);
    const auto app = at->second.find(row.app_name);
    app->second -= row.accept_count;
    if (app->second == 0) at->second.erase(app);
    if (at->second.empty()) part.erase(at);
  }
  auto next = std::make_shared<TypoPatternAppHistory>(*this);
  next->by_pattern_ = edit.Take();
  return next;
}

std::optional<std::string> TypoPatternAppHistory::DominantApp(
    const std::vector<int64_t>& ids) const {
  Apps together;
  for (const auto id : ids)
    if (const auto* const apps = by_pattern_.Find(id))
      for (const auto& [app, count] : *apps) together[app] = SaturatingAdd(together[app], count);
  const auto top =
      std::max_element(together.begin(), together.end(),
                       [](const auto& a, const auto& b) { return a.second < b.second; });
  if (top == together.end()) return std::nullopt;
  const bool tied = std::any_of(together.begin(), together.end(), [&](const auto& app) {
    return app.first != top->first && app.second == top->second;
  });
  return tied ? std::nullopt : std::optional<std::string>(top->first);
}

void TypoLearningCache::Drop() {
  store_ = nullptr;
  patterns_.reset();
  reading_pairs_.reset();
  apps_.reset();
}

void TypoLearningCache::Follow(const learning::TypoLearningStore& store) {
  if (store_ == &store) return;
  Drop();
  store_ = &store;
}

std::shared_ptr<const TypoPatternIndex> TypoLearningCache::Patterns(
    const learning::TypoLearningStore& store) {
  Follow(store);
  if (patterns_) return patterns_;
  bool complete = false;
  auto patterns = std::make_shared<const TypoPatternIndex>(store.Patterns(&complete));
  if (complete) patterns_ = patterns;
  return patterns;
}

std::shared_ptr<const TypoReadingPairHistory> TypoLearningCache::ReadingPairs(
    const learning::TypoLearningStore& store) {
  Follow(store);
  if (reading_pairs_) return reading_pairs_;
  bool complete = false;
  auto reading_pairs =
      std::make_shared<const TypoReadingPairHistory>(store.EventReadingPairs(&complete));
  if (complete) reading_pairs_ = reading_pairs;
  return reading_pairs;
}

std::shared_ptr<const TypoPatternAppHistory> TypoLearningCache::Apps(
    const learning::TypoLearningStore& store) {
  Follow(store);
  if (apps_) return apps_;
  bool complete = false;
  auto apps = std::make_shared<const TypoPatternAppHistory>(store.PatternAppAccepts(&complete));
  if (complete) apps_ = apps;
  return apps;
}

// Record and Save take the held versions out before the store changes, so that a version comes
// back only once it has followed the change; any other way out leaves the cache dropped.
std::optional<int64_t> TypoLearningCache::Record(learning::TypoLearningStore& store,
                                                 const learning::TypoPatternEvent& event) {
  Follow(store);
  auto patterns = std::exchange(patterns_, nullptr);
  auto reading_pairs = std::exchange(reading_pairs_, nullptr);
  auto apps = std::exchange(apps_, nullptr);
  const auto id = store.RecordPatternEvent(event);
  if (!id) {
    // Refused, or rolled back.
    patterns_ = std::move(patterns);
    reading_pairs_ = std::move(reading_pairs);
    apps_ = std::move(apps);
    return id;
  }
  // The event is in the store whether or not the versions can follow it.
  const bool accepted = event.outcome == learning::TypoPatternOutcome::Accept;
  try {
    if (patterns)
      if (const auto row = store.Pattern(*id)) patterns_ = patterns->WithRow(*row);
    if (reading_pairs)
      reading_pairs_ = reading_pairs->With({{event.observed_reading, event.corrected_reading,
                                             accepted ? 1U : 0U, accepted ? 0U : 1U}},
                                           {});
    if (apps)
      apps_ = accepted && !event.app_name.empty() ? apps->With({{*id, event.app_name, 1U}}, {})
                                                  : std::move(apps);
  } catch (const std::bad_alloc&) {
    Drop();
  }
  return id;
}

bool TypoLearningCache::Save(learning::TypoLearningStore& store, uint64_t now_epoch_sec) {
  Follow(store);
  auto patterns = std::exchange(patterns_, nullptr);
  auto reading_pairs = std::exchange(reading_pairs_, nullptr);
  auto apps = std::exchange(apps_, nullptr);
  // The retention limits apply in memory before the write, so the versions follow a failed save
  // as well.
  std::optional<learning::TypoRetentionRemovals> removals;
  const bool saved = store.Save(now_epoch_sec, &removals);
  if (!removals) return saved;
  try {
    if (patterns)
      patterns_ = removals->pattern_ids.empty() ? std::move(patterns)
                                                : patterns->WithoutRows(removals->pattern_ids);
    if (reading_pairs)
      reading_pairs_ = removals->events.empty() ? std::move(reading_pairs)
                                                : reading_pairs->With({}, removals->events);
    if (apps)
      apps_ =
          removals->app_accepts.empty() ? std::move(apps) : apps->With({}, removals->app_accepts);
  } catch (const std::bad_alloc&) {
    Drop();
  }
  return saved;
}

TypoPatternLookup::TypoPatternLookup(const TypoPatternIndex& index, uint64_t now_epoch_sec,
                                     const TypoGuards& guards, const TypoPatternAppHistory* apps,
                                     std::string app)
    : index_(index),
      now_epoch_sec_(now_epoch_sec),
      guards_(guards),
      apps_(apps),
      app_(std::move(app)) {}

std::optional<correction::PersonalizedPattern> TypoPatternLookup::Find(
    correction::TypoType type, correction::EditSpace /*space*/,
    const std::vector<correction::CorrectionEdit>& edits) const {
  // The key and the reading alphabets of section 12.12.1 do not meet, so the patterns tell the
  // two spaces apart.
  const auto patterns = AbstractCorrectionEdits(edits);
  if (!patterns) return std::nullopt;
  const auto* row = index_.Find(correction::TypoTypeName(type), *patterns);
  if (!row) return std::nullopt;
  correction::PersonalizedPattern found;
  found.confidence = learning::ComputeTypoConfidence(row->accept_count, row->reject_count,
                                                     row->last_used_at, now_epoch_sec_, false);
  found.pattern_id = std::to_string(row->id);
  TypoHypothesisEvidence evidence;
  evidence.confidence = found.confidence;
  evidence.pattern = TypoPatternHistory{row->accept_count, row->reject_count};
  if (IsStrongTypoPattern(evidence, guards_))
    found.cost_reduction = kTypoPersonalCostReduction * found.confidence;
  return found;
}

std::optional<TypoPatternHistory> TypoPatternLookup::History(std::string_view pattern_id) const {
  const auto* row = index_.FindById(pattern_id);
  if (!row) return std::nullopt;
  return TypoPatternHistory{row->accept_count, row->reject_count};
}

std::optional<double> TypoPatternLookup::AppConfidence(std::string_view pattern_id) const {
  if (!apps_ || app_.empty()) return std::nullopt;
  const auto* row = index_.FindById(pattern_id);
  if (!row || apps_->DominantApp(index_.RowIds(pattern_id)) != app_) return std::nullopt;
  return learning::ComputeTypoConfidence(row->accept_count, row->reject_count, row->last_used_at,
                                         now_epoch_sec_, true);
}

}  // namespace azookey::host
