#include "TypoLearnedSnapshot.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "azookey/ipc/Json.h"
#include "azookey/learning/Sha256.h"
#include "azookey/learning/TypoPattern.h"

namespace azookey::bench {
namespace {

namespace j = azookey::ipc::json;

constexpr std::string_view kSnapshotFormat = "azookey-typo-learned-snapshot";
constexpr uint64_t kSecondsPerDay = 24ULL * 60 * 60;

std::string RequiredString(const j::Object& object, std::string_view key, size_t line) {
  const auto found = object.find(std::string(key));
  if (found == object.end() || !found->second.IsString() || found->second.AsString().empty()) {
    throw std::runtime_error("typo snapshot line " + std::to_string(line) +
                             ": field must be a non-empty string: " + std::string(key));
  }
  return found->second.AsString();
}

uint64_t RequiredCount(const j::Object& object, std::string_view key, size_t line) {
  const auto found = object.find(std::string(key));
  if (found == object.end() || !found->second.IsNumber()) {
    throw std::runtime_error("typo snapshot line " + std::to_string(line) +
                             ": field must be a number: " + std::string(key));
  }
  const double value = found->second.AsNumber();
  // Exact in a double up to 2^53, far beyond any epoch second.
  if (!(value >= 0.0) || value > 9007199254740992.0 || std::floor(value) != value) {
    throw std::runtime_error("typo snapshot line " + std::to_string(line) +
                             ": field must be a non-negative integer: " + std::string(key));
  }
  return static_cast<uint64_t>(value);
}

j::Object ParseObject(std::string_view text, size_t line) {
  auto parsed = j::Parse(text);
  if (!parsed || !parsed->IsObject()) {
    throw std::runtime_error("typo snapshot line " + std::to_string(line) +
                             ": invalid JSON object");
  }
  return parsed->AsObject();
}

std::string_view RowsName(TypoLearnRows rows) {
  return rows == TypoLearnRows::All ? "all" : "reachable";
}

std::string_view SplitName(TypoLearnSplit split) {
  return split == TypoLearnSplit::Half ? "half" : "all";
}

std::string_view CountName(TypoLearnCount count) {
  return count == TypoLearnCount::Row ? "row" : "pattern";
}

learning::TypoPatternEvent MakeEvent(const TypoSnapshotRow& row,
                                     learning::TypoPatternOutcome outcome, uint64_t now_epoch_sec) {
  // As InferenceEngine::RecordTypoPatternLocked fills it, without an app (as with the default
  // typoCorrection.recordAppName off) and without the left context, which the pattern index does
  // not match on.
  learning::TypoPatternEvent event;
  event.observed_pattern = row.observed_pattern;
  event.intended_pattern = row.intended_pattern;
  event.typo_type = row.typo_type;
  event.observed_reading = row.observed_reading;
  event.corrected_reading = row.corrected_reading;
  event.selected_surface = row.selected_surface;
  event.outcome = outcome;
  event.now_epoch_sec = now_epoch_sec;
  return event;
}

void AppendEvents(const TypoSnapshotRow& row, const TypoLearnPlan& plan, uint64_t now_epoch_sec,
                  std::vector<learning::TypoPatternEvent>& events) {
  for (uint32_t i = 0; i < plan.accepts; ++i)
    events.push_back(MakeEvent(row, learning::TypoPatternOutcome::Accept, now_epoch_sec));
  for (uint32_t i = 0; i < plan.rejects; ++i)
    events.push_back(MakeEvent(row, learning::TypoPatternOutcome::Reject, now_epoch_sec));
}

}  // namespace

std::string TypoPatternKey(std::string_view typo_type, std::string_view observed_pattern,
                           std::string_view intended_pattern) {
  // Neither a typo_type nor a section 12.12.1 pattern holds a tab.
  std::string key(typo_type);
  key.append(1, '\t').append(observed_pattern).append(1, '\t').append(intended_pattern);
  return key;
}

TypoSnapshot ParseTypoSnapshot(std::string_view text) {
  TypoSnapshot snapshot;
  bool header = false;
  std::set<std::string, std::less<>> ids;
  size_t line_number = 0;
  size_t start = 0;
  while (start <= text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string_view::npos) end = text.size();
    auto line = text.substr(start, end - start);
    start = end + 1;
    ++line_number;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    const auto object = ParseObject(line, line_number);
    if (!header) {
      if (RequiredString(object, "format", line_number) != kSnapshotFormat ||
          RequiredCount(object, "version", line_number) != 1) {
        throw std::runtime_error("typo snapshot: unsupported format or version");
      }
      snapshot.reference_epoch_sec = RequiredCount(object, "reference_epoch_sec", line_number);
      if (snapshot.reference_epoch_sec == 0)
        throw std::runtime_error("typo snapshot: reference_epoch_sec must be positive");
      snapshot.eval_dataset_sha256 = RequiredString(object, "eval_dataset_sha256", line_number);
      header = true;
      continue;
    }
    TypoSnapshotRow row;
    row.id = RequiredString(object, "id", line_number);
    row.observed_reading = RequiredString(object, "observed_reading", line_number);
    row.corrected_reading = RequiredString(object, "corrected_reading", line_number);
    row.selected_surface = RequiredString(object, "selected_surface", line_number);
    row.typo_type = RequiredString(object, "typo_type", line_number);
    row.observed_pattern = RequiredString(object, "observed_pattern", line_number);
    row.intended_pattern = RequiredString(object, "intended_pattern", line_number);
    const auto reachable = object.find("reachable");
    if (reachable == object.end() || !reachable->second.IsBool()) {
      throw std::runtime_error("typo snapshot line " + std::to_string(line_number) +
                               ": field must be a boolean: reachable");
    }
    row.reachable = reachable->second.AsBool();
    // The store would refuse these; fail here, before a run measures an empty store.
    if (!learning::IsKnownTypoType(row.typo_type) ||
        !learning::IsValidTypoPattern(row.observed_pattern) ||
        !learning::IsValidTypoPattern(row.intended_pattern)) {
      throw std::runtime_error("typo snapshot line " + std::to_string(line_number) +
                               ": invalid typo_type or pattern");
    }
    if (!ids.insert(row.id).second) {
      throw std::runtime_error("typo snapshot line " + std::to_string(line_number) +
                               ": duplicate id: " + row.id);
    }
    snapshot.rows.push_back(std::move(row));
  }
  if (!header) throw std::runtime_error("typo snapshot: missing header");
  return snapshot;
}

TypoSnapshot ReadTypoSnapshot(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) throw std::runtime_error("failed to open typo snapshot: " + path.string());
  const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  return ParseTypoSnapshot(text);
}

std::string SerializeTypoSnapshot(const TypoSnapshot& snapshot) {
  std::string output;
  j::Object header;
  header.emplace("eval_dataset_sha256", j::Value(snapshot.eval_dataset_sha256));
  header.emplace("format", j::Value(std::string(kSnapshotFormat)));
  header.emplace("reference_epoch_sec", j::Value(snapshot.reference_epoch_sec));
  header.emplace("version", j::Value(1));
  output += j::Stringify(j::Value(std::move(header)));
  output += '\n';
  for (const auto& row : snapshot.rows) {
    j::Object object;
    object.emplace("corrected_reading", j::Value(row.corrected_reading));
    object.emplace("id", j::Value(row.id));
    object.emplace("intended_pattern", j::Value(row.intended_pattern));
    object.emplace("observed_pattern", j::Value(row.observed_pattern));
    object.emplace("observed_reading", j::Value(row.observed_reading));
    object.emplace("reachable", j::Value(row.reachable));
    object.emplace("selected_surface", j::Value(row.selected_surface));
    object.emplace("typo_type", j::Value(row.typo_type));
    output += j::Stringify(j::Value(std::move(object)));
    output += '\n';
  }
  return output;
}

TypoLearnedStore PlanTypoLearnedStore(const TypoSnapshot& snapshot, const TypoLearnPlan& plan) {
  if (plan.accepts == 0 && plan.rejects == 0)
    throw std::invalid_argument("--typo-learn-accepts and --typo-learn-rejects are both 0");
  const uint64_t age_sec = static_cast<uint64_t>(plan.age_days) * kSecondsPerDay;
  if (age_sec >= snapshot.reference_epoch_sec)
    throw std::invalid_argument("--typo-learn-age-days reaches before the epoch");
  const uint64_t event_time = snapshot.reference_epoch_sec - age_sec;

  // The selected rows, in file order, grouped by the pattern the index matches on.
  std::map<std::string, std::vector<const TypoSnapshotRow*>, std::less<>> by_pattern;
  for (const auto& row : snapshot.rows) {
    if (plan.rows == TypoLearnRows::Reachable && !row.reachable) continue;
    by_pattern[TypoPatternKey(row.typo_type, row.observed_pattern, row.intended_pattern)].push_back(
        &row);
  }
  if (by_pattern.empty()) throw std::invalid_argument("the typo snapshot selects no pattern");

  TypoLearnedStore learned;
  // Half: every other pattern in key order, so the same snapshot always splits the same way.
  size_t index = 0;
  for (const auto& [key, rows] : by_pattern) {
    const bool learn = plan.split == TypoLearnSplit::All || index++ % 2 == 0;
    if (!learn) continue;
    learned.learned_pattern_keys.insert(key);
    if (plan.count == TypoLearnCount::Pattern) {
      AppendEvents(*rows.front(), plan, event_time, learned.events);
    } else {
      // Row: each row adds its own events to the shared pattern, as repeated commits would.
      for (const auto* row : rows) AppendEvents(*row, plan, event_time, learned.events);
    }
  }
  // A row is learned when its pattern is in the store, whether or not the plan selected the row.
  for (const auto& row : snapshot.rows) {
    if (learned.learned_pattern_keys.contains(
            TypoPatternKey(row.typo_type, row.observed_pattern, row.intended_pattern)))
      learned.learned_case_ids.insert(row.id);
  }

  std::ostringstream canonical;
  canonical << "azookey-typo-learned-store 1\nreference_epoch_sec=" << snapshot.reference_epoch_sec
            << '\n';
  for (const auto& event : learned.events) {
    canonical << (event.outcome == learning::TypoPatternOutcome::Accept ? "accept" : "reject")
              << '\t' << event.typo_type << '\t' << event.observed_pattern << '\t'
              << event.intended_pattern << '\t' << event.observed_reading << '\t'
              << event.corrected_reading << '\t' << event.selected_surface << '\t'
              << event.now_epoch_sec << '\n';
  }
  learned.learning_state = "sha256:" + learning::Sha256Hex(canonical.str());

  std::ostringstream description;
  description << "rows=" << RowsName(plan.rows) << ";split=" << SplitName(plan.split)
              << ";count=" << CountName(plan.count) << ";accepts=" << plan.accepts
              << ";rejects=" << plan.rejects << ";age_days=" << plan.age_days
              << ";patterns=" << learned.learned_pattern_keys.size()
              << ";events=" << learned.events.size();
  learned.description = description.str();
  return learned;
}

bool RecordTypoLearnedStore(learning::TypoLearningStore& store, const TypoLearnedStore& learned) {
  return std::all_of(learned.events.begin(), learned.events.end(), [&](const auto& event) {
    return store.RecordPatternEvent(event).has_value();
  });
}

}  // namespace azookey::bench
