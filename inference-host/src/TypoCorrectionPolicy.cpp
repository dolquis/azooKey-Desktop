#include "azookey/host/TypoCorrectionPolicy.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <string>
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

uint32_t SaturatingAdd(uint32_t a, uint32_t b) {
  return b > (std::numeric_limits<uint32_t>::max)() - a ? (std::numeric_limits<uint32_t>::max)()
                                                        : a + b;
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

double TypoScore(const TypoHypothesisEvidence& evidence, double top1_strength,
                 const TypoGuards& guards) {
  double penalty = NetReject(evidence) >= 1 ? kTypoRejectPenalty : 0.0;
  penalty += kTypoStrongTop1Penalty * (std::max)(0.0, top1_strength - kTypoStrongTop1);
  penalty += kTypoLowConfidencePenalty *
             (std::max)(0.0, guards.min_confidence_for_ranking - evidence.confidence);
  const double score =
      evidence.confidence * evidence.dictionary_hit_score * evidence.reading_similarity - penalty;
  return std::clamp(score, 0.0, 1.0);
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
// Best typo_score first, the given order on a tie.
std::vector<size_t> TypoScoreOrder(const std::vector<TypoHypothesisWord>& words,
                                   double top1_strength, const TypoGuards& guards) {
  std::vector<std::pair<double, size_t>> scored;
  scored.reserve(words.size());
  for (size_t i = 0; i < words.size(); ++i)
    scored.emplace_back(TypoScore(words[i].evidence, top1_strength, guards), i);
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

  std::optional<core::Candidate> lead;
  std::vector<core::Candidate> frame;
  std::vector<bool> taken(words.size(), false);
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
    if (!suggestions_only && mode == TypoCorrectionMode::Aggressive && !lead &&
        TypoHypothesisMayLead(word.evidence, top1_strength, guards)) {
      lead = std::move(word.candidate);
      continue;
    }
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
  // PlaceTypoHypothesisWords's own walk in typo_score order: which word leads, if any.
  if (may_lead) {
    std::vector<std::string> placed;
    size_t frame = 0;
    for (const auto index : plan.order) {
      if (frame + (plan.lead ? 1 : 0) == max_words) break;
      const auto& surface = words[index].candidate.surface;
      if (in_candidates(surface) ||
          std::find(placed.begin(), placed.end(), surface) != placed.end())
        continue;
      placed.push_back(surface);
      if (!plan.lead && TypoHypothesisMayLead(words[index].evidence, top1_strength, guards))
        plan.lead = index;
      else
        ++frame;
    }
  }
  std::vector<std::string> seen;
  if (plan.lead) seen.push_back(words[*plan.lead].candidate.surface);
  for (const auto index : plan.order) {
    if (plan.lead && index == *plan.lead) continue;
    const auto& word = words[index];
    if (in_candidates(word.candidate.surface) ||
        std::find(seen.begin(), seen.end(), word.candidate.surface) != seen.end())
      continue;
    seen.push_back(word.candidate.surface);
    if (may_lead && !plan.lead && TypoHypothesisMayLead(word.evidence, top1_strength, guards))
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

TypoPatternIndex::TypoPatternIndex(const std::vector<learning::TypoPatternRecord>& patterns) {
  for (const auto& pattern : patterns) {
    auto key = PatternKey(pattern.typo_type, pattern.observed_pattern, pattern.intended_pattern);
    auto [at, added] = by_key_.try_emplace(key, pattern);
    auto& row = at->second;
    if (!added) {
      row.accept_count = SaturatingAdd(row.accept_count, pattern.accept_count);
      row.reject_count = SaturatingAdd(row.reject_count, pattern.reject_count);
      if (pattern.last_used_at && (!row.last_used_at || *pattern.last_used_at > *row.last_used_at))
        row.last_used_at = pattern.last_used_at;
      if (pattern.id < row.id) {
        key_by_id_.erase(std::to_string(row.id));
        row.id = pattern.id;
      }
    }
    key_by_id_.insert_or_assign(std::to_string(row.id), std::move(key));
    max_accept_count_ = (std::max)(max_accept_count_, row.accept_count);
  }
}

TypoReadingPairHistory::TypoReadingPairHistory(
    const std::vector<learning::TypoEventReadingPair>& pairs) {
  for (const auto& pair : pairs) {
    auto& row = by_readings_[pair.observed_reading][pair.corrected_reading];
    row.accept_count = SaturatingAdd(row.accept_count, pair.accept_count);
    row.reject_count = SaturatingAdd(row.reject_count, pair.reject_count);
  }
}

bool TypoReadingPairHistory::Accepted(std::string_view observed_reading,
                                      std::string_view corrected_reading) const {
  const auto observed = by_readings_.find(observed_reading);
  if (observed == by_readings_.end()) return false;
  const auto corrected = observed->second.find(corrected_reading);
  return corrected != observed->second.end() &&
         TypoReadingPairAccepted(corrected->second.accept_count, corrected->second.reject_count);
}

const learning::TypoPatternRecord* TypoPatternIndex::Find(std::string_view typo_type,
                                                          const TypoPatternPair& patterns) const {
  const auto at = by_key_.find(PatternKey(typo_type, patterns.observed, patterns.intended));
  return at == by_key_.end() ? nullptr : &at->second;
}

const learning::TypoPatternRecord* TypoPatternIndex::FindById(std::string_view pattern_id) const {
  const auto key = key_by_id_.find(pattern_id);
  if (key == key_by_id_.end()) return nullptr;
  const auto at = by_key_.find(key->second);
  return at == by_key_.end() ? nullptr : &at->second;
}

TypoPatternLookup::TypoPatternLookup(const TypoPatternIndex& index, uint64_t now_epoch_sec,
                                     const TypoGuards& guards)
    : index_(index), now_epoch_sec_(now_epoch_sec), guards_(guards) {}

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

}  // namespace azookey::host
