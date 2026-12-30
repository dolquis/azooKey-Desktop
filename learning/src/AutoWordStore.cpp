#include "azookey/learning/AutoWordStore.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

#include "azookey/core/DoubleArrayTrie.h"
#include "azookey/learning/AtomicFile.h"

namespace azookey::learning {

namespace {

constexpr std::string_view kColumnHeader =
    "# surface\treading\tsource\tstate\tcount\tfirst_seen_epoch\tlast_seen_epoch\tscore";

std::string EscapeTsvField(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (const char ch : value) {
    switch (ch) {
      case '\\':
        escaped += "\\\\";
        break;
      case '\t':
        escaped += "\\t";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '#':
        // Load() skips a line that starts with '#' as a comment, so a surface
        // beginning with one would make the whole record vanish on reload.
        escaped += "\\#";
        break;
      default:
        escaped.push_back(ch);
        break;
    }
  }
  return escaped;
}

std::string UnescapeTsvField(const std::string& value) {
  std::string unescaped;
  unescaped.reserve(value.size());
  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] != '\\' || i + 1 == value.size()) {
      unescaped.push_back(value[i]);
      continue;
    }
    const char escaped = value[++i];
    switch (escaped) {
      case '\\':
        unescaped.push_back('\\');
        break;
      case 't':
        unescaped.push_back('\t');
        break;
      case 'n':
        unescaped.push_back('\n');
        break;
      case 'r':
        unescaped.push_back('\r');
        break;
      case '#':
        unescaped.push_back('#');
        break;
      default:
        unescaped.push_back('\\');
        unescaped.push_back(escaped);
        break;
    }
  }
  return unescaped;
}

template <typename T>
bool ParseUnsigned(std::string_view token, T& value) {
  if (token.empty()) return false;
  T parsed = 0;
  const char* const first = token.data();
  const char* const last = first + token.size();
  const auto result = std::from_chars(first, last, parsed);
  if (result.ec != std::errc{} || result.ptr != last) return false;
  value = parsed;
  return true;
}

bool ParseScore(std::string_view token, double& value) {
  if (token.empty()) return false;
  double parsed = 0.0;
  const char* const first = token.data();
  const char* const last = first + token.size();
  const auto result = std::from_chars(first, last, parsed);
  if (result.ec != std::errc{} || result.ptr != last || !std::isfinite(parsed)) return false;
  value = parsed;
  return true;
}

// Shortest representation that parses back to the same double. A stream's
// default six significant digits would drift the value on every Save/Load.
std::string FormatScore(double score) {
  char buffer[32];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), score);
  if (result.ec != std::errc{}) return "0";
  return std::string(buffer, result.ptr);
}

void LogMalformedLine(const std::filesystem::path& path, size_t line_number) {
  const auto utf8_path = path.u8string();
  const std::string display_path(reinterpret_cast<const char*>(utf8_path.data()), utf8_path.size());
  std::cerr << "AutoWordStore: skipped malformed record in " << display_path << ":" << line_number
            << '\n';
}

}  // namespace

std::string_view AutoWordSourceName(AutoWordSource source) {
  return source == AutoWordSource::Trending ? "trending" : "mining";
}

std::string_view AutoWordStateName(AutoWordState state) {
  switch (state) {
    case AutoWordState::Confirmed:
      return "confirmed";
    case AutoWordState::Rejected:
      return "rejected";
    case AutoWordState::Pending:
      break;
  }
  return "pending";
}

bool ParseAutoWordSource(std::string_view value, AutoWordSource& out) {
  if (value == "mining") {
    out = AutoWordSource::Mining;
    return true;
  }
  if (value == "trending") {
    out = AutoWordSource::Trending;
    return true;
  }
  return false;
}

bool ParseAutoWordState(std::string_view value, AutoWordState& out) {
  if (value == "pending") {
    out = AutoWordState::Pending;
    return true;
  }
  if (value == "confirmed") {
    out = AutoWordState::Confirmed;
    return true;
  }
  if (value == "rejected") {
    out = AutoWordState::Rejected;
    return true;
  }
  return false;
}

AutoWordStore::AutoWordStore(std::filesystem::path path, const ByteCrypto* crypto)
    : path_(std::move(path)), crypto_(crypto ? crypto : &DpapiCrypto()) {}

AutoWordStore::Table::Words& AutoWordStore::Table::GetOrAddReading(const std::string& reading) {
  const auto [it, inserted] = by_reading.try_emplace(reading);
  if (inserted) {
    for (const auto& key : core::ReadingAliases(core::NormalizeReading(reading)))
      if (key != reading) prefix_readings[key].insert(reading);
  }
  return it->second;
}

AutoWordStore::Table::Readings::iterator AutoWordStore::Table::EraseReading(
    Readings::iterator reading) {
  for (const auto& key : core::ReadingAliases(core::NormalizeReading(reading->first))) {
    if (key == reading->first) continue;
    const auto originals = prefix_readings.find(key);
    if (originals == prefix_readings.end()) continue;
    originals->second.erase(reading->first);
    if (originals->second.empty()) prefix_readings.erase(originals);
  }
  return by_reading.erase(reading);
}

void AutoWordStore::Table::Swap(Table& other) noexcept {
  by_reading.swap(other.by_reading);
  prefix_readings.swap(other.prefix_readings);
}

AutoWord* AutoWordStore::FindLocked(const std::string& surface, const std::string& reading) {
  const auto by_reading = table_.by_reading.find(reading);
  if (by_reading == table_.by_reading.end()) return nullptr;
  const auto entry = by_reading->second.find(surface);
  if (entry == by_reading->second.end()) return nullptr;
  return &entry->second;
}

bool AutoWordStore::Observe(const std::string& surface, const std::string& reading,
                            uint64_t now_epoch, uint32_t promote_threshold, bool auto_promote) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  if (auto* existing = FindLocked(surface, reading)) {
    // A rejected word stays rejected: not even its count moves, so it cannot
    // creep back above the promotion threshold.
    if (existing->state == AutoWordState::Rejected) return false;
    ++revision_;
    if (existing->count < (std::numeric_limits<uint32_t>::max)()) ++existing->count;
    existing->last_seen_epoch = now_epoch;
    if (auto_promote && existing->state == AutoWordState::Pending &&
        existing->count >= promote_threshold) {
      existing->state = AutoWordState::Confirmed;
      return true;
    }
    return false;
  }

  AutoWord word;
  word.surface = surface;
  word.reading = reading;
  word.source = AutoWordSource::Mining;
  word.state = AutoWordState::Pending;
  word.count = 1;
  word.first_seen_epoch = now_epoch;
  word.last_seen_epoch = now_epoch;
  // A threshold of 1 means the very first sighting is enough to register.
  const bool promoted = auto_promote && word.count >= promote_threshold;
  if (promoted) word.state = AutoWordState::Confirmed;
  table_.GetOrAddReading(reading).emplace(surface, std::move(word));
  ++revision_;
  return promoted;
}

void AutoWordStore::IngestTrending(const std::vector<AutoWord>& batch, uint64_t now_epoch,
                                   bool auto_promote) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  for (const auto& incoming : batch) {
    // A trending entry without a reading cannot be looked up later.
    if (incoming.surface.empty() || incoming.reading.empty()) continue;

    if (auto* existing = FindLocked(incoming.surface, incoming.reading)) {
      if (existing->state == AutoWordState::Rejected) continue;
      ++revision_;
      // Source stays Mining when the user has typed the word themselves: local
      // evidence outranks the remote list.
      existing->last_seen_epoch = now_epoch;
      existing->score = std::max(existing->score, incoming.score);
      if (auto_promote && existing->state == AutoWordState::Pending) {
        existing->state = AutoWordState::Confirmed;
      }
      continue;
    }

    AutoWord word = incoming;
    word.source = AutoWordSource::Trending;
    word.state = auto_promote ? AutoWordState::Confirmed : AutoWordState::Pending;
    word.first_seen_epoch = now_epoch;
    word.last_seen_epoch = now_epoch;
    table_.GetOrAddReading(word.reading).emplace(word.surface, std::move(word));
    ++revision_;
  }
}

std::vector<AutoWord> AutoWordStore::ListByState(AutoWordState state) const {
  std::lock_guard<std::mutex> lock(table_mutex_);
  std::vector<AutoWord> result;
  for (const auto& [reading, surfaces] : table_.by_reading) {
    for (const auto& [surface, word] : surfaces) {
      if (word.state == state) result.push_back(word);
    }
  }
  return result;
}

bool AutoWordStore::SetStateLocked(const std::string& surface, const std::string& reading,
                                   AutoWordState state) {
  auto* word = FindLocked(surface, reading);
  if (!word) return false;
  if (word->state == state) return false;
  word->state = state;
  ++revision_;
  return true;
}

bool AutoWordStore::Confirm(const std::string& surface, const std::string& reading) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  return SetStateLocked(surface, reading, AutoWordState::Confirmed);
}

bool AutoWordStore::Reject(const std::string& surface, const std::string& reading) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  // Rejected entries are kept, not erased: the record is what stops the word
  // from being mined again.
  return SetStateLocked(surface, reading, AutoWordState::Rejected);
}

std::optional<AutoWordState> AutoWordStore::SetState(const std::string& surface,
                                                     const std::string& reading,
                                                     AutoWordState state) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  auto* word = FindLocked(surface, reading);
  if (!word) return std::nullopt;
  const AutoWordState previous = word->state;
  word->state = state;
  ++revision_;
  return previous;
}

bool AutoWordStore::CompareAndSetState(const std::string& surface, const std::string& reading,
                                       AutoWordState expected, AutoWordState desired) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  auto* word = FindLocked(surface, reading);
  if (!word || word->state != expected) return false;
  word->state = desired;
  ++revision_;
  return true;
}

std::vector<AutoWord> AutoWordStore::LookupConfirmed(const std::string& reading) const {
  std::lock_guard<std::mutex> lock(table_mutex_);
  std::vector<AutoWord> result;
  const auto by_reading = table_.by_reading.find(reading);
  if (by_reading == table_.by_reading.end()) return result;
  for (const auto& [surface, word] : by_reading->second) {
    if (word.state == AutoWordState::Confirmed) result.push_back(word);
  }
  return result;
}

std::vector<AutoWordPrefixMatch> AutoWordStore::LookupConfirmedPrefixes(
    std::string_view normalized_reading) const {
  // Each lattice position reads the published table separately. If a state change races a
  // conversion, earlier positions may retain the old state. The next conversion sees the change.
  std::lock_guard<std::mutex> lock(table_mutex_);
  std::vector<AutoWordPrefixMatch> result;
  const auto append = [&](std::string_view reading, size_t key_bytes) {
    const auto it = table_.by_reading.find(reading);
    if (it == table_.by_reading.end()) return;
    for (const auto& [surface, word] : it->second)
      if (word.state == AutoWordState::Confirmed) result.push_back({key_bytes, surface});
  };
  for (size_t length = 1; length <= normalized_reading.size(); ++length) {
    if (length != normalized_reading.size() &&
        (static_cast<uint8_t>(normalized_reading[length]) & 0xc0) == 0x80)
      continue;
    const auto key = normalized_reading.substr(0, length);
    append(key, length);
    const auto originals = table_.prefix_readings.find(key);
    if (originals != table_.prefix_readings.end())
      for (const auto& reading : originals->second) append(reading, length);
  }
  return result;
}

size_t AutoWordStore::PrunePending(uint64_t now_epoch, uint64_t max_age_sec) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  size_t removed = 0;
  for (auto reading = table_.by_reading.begin(); reading != table_.by_reading.end();) {
    auto& surfaces = reading->second;
    for (auto surface = surfaces.begin(); surface != surfaces.end();) {
      const AutoWord& word = surface->second;
      // A last_seen in the future (clock change) must not read as an enormous
      // age and sweep a word the user just typed.
      const bool expired = word.state == AutoWordState::Pending &&
                           now_epoch > word.last_seen_epoch &&
                           now_epoch - word.last_seen_epoch > max_age_sec;
      if (expired) {
        surface = surfaces.erase(surface);
        ++removed;
      } else {
        ++surface;
      }
    }
    reading = surfaces.empty() ? table_.EraseReading(reading) : std::next(reading);
  }
  return removed;
}

size_t AutoWordStore::Size() const {
  std::lock_guard<std::mutex> lock(table_mutex_);
  size_t count = 0;
  for (const auto& [reading, surfaces] : table_.by_reading) count += surfaces.size();
  return count;
}

void AutoWordStore::Reset() {
  Table empty;
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  table_.Swap(empty);
  ++revision_;
}

bool AutoWordStore::Load(TransientReadRetry* retry) {
  const auto turn = TakeSaveTurn();
  std::lock_guard<std::mutex> lock(mutex_);
  Table loaded;
  std::string text;
  const auto source = ReadProtectedText(path_, *crypto_, text, retry);
  bool blocked = source == ProtectedFileSource::Error;
  if (source != ProtectedFileSource::Missing && source != ProtectedFileSource::Error) {
    ParseText(text, loaded);
    if (source == ProtectedFileSource::Plaintext && !MigratePlaintextFile(path_, text, *crypto_)) {
      blocked = true;
    }
  }
  SecureErase(text);
  {
    std::lock_guard<std::mutex> table_lock(table_mutex_);
    table_.Swap(loaded);
    saved_revision_ = ++revision_;
    save_blocked_by_load_failure_ = blocked;
  }
  return !blocked;
}

bool AutoWordStore::LoadText(std::string_view text) {
  std::lock_guard<std::mutex> lock(mutex_);
  Table loaded;
  const bool valid = ParseText(text, loaded);
  {
    std::lock_guard<std::mutex> table_lock(table_mutex_);
    table_.Swap(loaded);
    ++revision_;
  }
  return valid;
}

bool AutoWordStore::save_blocked() const {
  std::lock_guard<std::mutex> lock(table_mutex_);
  return save_blocked_by_load_failure_;
}

bool AutoWordStore::ParseText(std::string_view text, Table& table) const {
  bool all_valid = true;
  std::istringstream ifs{std::string(text)};

  std::string line;
  size_t line_number = 0;
  while (std::getline(ifs, line)) {
    ++line_number;
    if (line.empty() || line.front() == '#') continue;

    std::istringstream iss(line);
    std::string fields[8];
    bool complete = true;
    for (size_t i = 0; i < 8 && complete; ++i) {
      // The last column runs to end of line; the rest are tab-delimited.
      complete = static_cast<bool>(i + 1 == 8 ? std::getline(iss, fields[i])
                                              : std::getline(iss, fields[i], '\t'));
    }
    if (!complete) {
      all_valid = false;
      LogMalformedLine(path_, line_number);
      continue;
    }

    AutoWord word;
    word.surface = UnescapeTsvField(fields[0]);
    word.reading = UnescapeTsvField(fields[1]);
    if (word.surface.empty() || word.reading.empty() ||
        !ParseAutoWordSource(fields[2], word.source) ||
        !ParseAutoWordState(fields[3], word.state) || !ParseUnsigned(fields[4], word.count) ||
        !ParseUnsigned(fields[5], word.first_seen_epoch) ||
        !ParseUnsigned(fields[6], word.last_seen_epoch) || !ParseScore(fields[7], word.score)) {
      all_valid = false;
      LogMalformedLine(path_, line_number);
      continue;
    }
    table.GetOrAddReading(word.reading).emplace(word.surface, std::move(word));
  }
  return all_valid;
}

bool AutoWordStore::Save() const {
  const auto turn = TakeSaveTurn();
  return SaveInTurn();
}

bool AutoWordStore::SaveUnsaved() const {
  const auto turn = TakeSaveTurn();
  return !dirty() || SaveInTurn();
}

bool AutoWordStore::dirty() const {
  std::lock_guard<std::mutex> lock(table_mutex_);
  return revision_ != saved_revision_;
}

bool AutoWordStore::SaveInTurn() const {
  Table snapshot;
  uint64_t revision = 0;
  {
    std::lock_guard<std::mutex> table_lock(table_mutex_);
    snapshot = table_;
    revision = revision_;
  }
  if (!SaveSnapshot(snapshot)) return false;
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  saved_revision_ = revision;
  return true;
}

bool AutoWordStore::SaveSnapshot(const Table& table) const {
  if (save_blocked_by_load_failure_) return false;
  auto text = SerializeTable(table);
  const bool saved = WriteProtectedText(path_, text, *crypto_);
  SecureErase(text);
  return saved;
}

AutoWordSaveOutcome AutoWordStore::SetStateAndSave(const std::string& surface,
                                                   const std::string& reading, AutoWordState state,
                                                   const SaveTurn&) {
  Table replacement;
  uint64_t revision = 0;
  bool unchanged = false;
  {
    std::lock_guard<std::mutex> table_lock(table_mutex_);
    const auto* word = FindLocked(surface, reading);
    if (!word) return AutoWordSaveOutcome::NotFound;
    unchanged = word->state == state;
    if (unchanged && revision_ == saved_revision_) return AutoWordSaveOutcome::Unchanged;
    if (!unchanged) replacement = table_;
    revision = revision_;
  }
  // The state may be one that a commit or an import recorded and has not saved yet.
  if (unchanged)
    return SaveInTurn() ? AutoWordSaveOutcome::Unchanged : AutoWordSaveOutcome::SaveFailed;
  replacement.by_reading.at(reading).at(surface).state = state;
  if (!SaveSnapshot(replacement)) return AutoWordSaveOutcome::SaveFailed;
  // Only the state goes into the table, which may have taken words since the copy.
  std::lock_guard<std::mutex> lock(mutex_);
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  if (auto* word = FindLocked(surface, reading)) word->state = state;
  saved_revision_ = revision;
  return AutoWordSaveOutcome::Changed;
}

bool AutoWordStore::ResetAndSave(const SaveTurn&) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (save_blocked_by_load_failure_ || !RemovePlaintextMigrationLeftovers(path_)) return false;
  Table empty;
  if (!SaveSnapshot(empty)) return false;
  std::lock_guard<std::mutex> table_lock(table_mutex_);
  table_.Swap(empty);
  saved_revision_ = ++revision_;
  return true;
}

std::string AutoWordStore::SerializeText() const {
  Table snapshot;
  {
    std::lock_guard<std::mutex> table_lock(table_mutex_);
    snapshot = table_;
  }
  return SerializeTable(snapshot);
}

std::string AutoWordStore::SerializeTable(const Table& table) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << kAutoWordStoreTsvHeader << '\n';
  // Written as a comment so the column order is documented in the file without
  // the reader having to tell a header row apart from a record.
  out << kColumnHeader << '\n';
  for (const auto& [reading, surfaces] : table.by_reading) {
    for (const auto& [surface, word] : surfaces) {
      out << EscapeTsvField(word.surface) << '\t' << EscapeTsvField(word.reading) << '\t'
          << AutoWordSourceName(word.source) << '\t' << AutoWordStateName(word.state) << '\t'
          << word.count << '\t' << word.first_seen_epoch << '\t' << word.last_seen_epoch << '\t'
          << FormatScore(word.score) << '\n';
    }
  }
  return out.str();
}

std::vector<AutoWord> AutoWordStore::All() const {
  std::lock_guard<std::mutex> lock(table_mutex_);
  std::vector<AutoWord> words;
  for (const auto& [reading, surfaces] : table_.by_reading) {
    for (const auto& [surface, word] : surfaces) words.push_back(word);
  }
  return words;
}

ImportCounts AutoWordStore::Merge(const AutoWordStore& other, ImportConflictPolicy policy) {
  if (&other == this) return {};
  std::scoped_lock lock(mutex_, other.mutex_);
  std::scoped_lock table_lock(table_mutex_, other.table_mutex_);
  ImportCounts counts;
  for (const auto& [reading, surfaces] : other.table_.by_reading) {
    for (const auto& [surface, word] : surfaces) {
      const auto [it, inserted] = table_.GetOrAddReading(reading).emplace(surface, word);
      if (inserted || policy != ImportConflictPolicy::KeepBoth) ++revision_;
      if (inserted) {
        ++counts.imported;
        continue;
      }
      ++counts.conflicts;
      auto& existing = it->second;
      switch (policy) {
        case ImportConflictPolicy::Merge: {
          // Counts add (learning-data-management-spec section 6). The local
          // state wins so that an import never revives a word the user rejected.
          const uint64_t sum = uint64_t{existing.count} + word.count;
          existing.count = static_cast<uint32_t>(
              std::min<uint64_t>(sum, (std::numeric_limits<uint32_t>::max)()));
          existing.first_seen_epoch = std::min(existing.first_seen_epoch, word.first_seen_epoch);
          existing.last_seen_epoch = std::max(existing.last_seen_epoch, word.last_seen_epoch);
          existing.score = std::max(existing.score, word.score);
          ++counts.imported;
          break;
        }
        case ImportConflictPolicy::Overwrite:
          existing = word;
          ++counts.imported;
          break;
        case ImportConflictPolicy::KeepBoth:
          ++counts.skipped;
          break;
      }
    }
  }
  return counts;
}

}  // namespace azookey::learning
