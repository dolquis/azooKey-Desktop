#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/ImportConflictPolicy.h"

namespace azookey::learning {

inline constexpr std::string_view kAutoWordStoreTsvHeader = "# azookey-auto-word-store v1";

// docs/auto-word-registration-spec.md section 3-3: pending entries that never
// reach confirmation are swept after this long.
inline constexpr uint64_t kAutoWordDefaultPendingMaxAgeSec = 90ULL * 24 * 60 * 60;

enum class AutoWordSource { Mining, Trending };
enum class AutoWordState { Pending, Confirmed, Rejected };
enum class AutoWordSaveOutcome { Changed, Unchanged, NotFound, SaveFailed };

struct AutoWord {
  std::string surface;
  std::string reading;
  AutoWordSource source{AutoWordSource::Mining};
  AutoWordState state{AutoWordState::Pending};
  // Observation frequency for mined words; a rank-derived seed for trending ones.
  uint32_t count{0};
  uint64_t first_seen_epoch{0};
  uint64_t last_seen_epoch{0};
  // Score used when the word is eventually injected as a candidate.
  double score{0.0};
};

struct AutoWordPrefixMatch {
  size_t key_bytes{};
  std::string surface;
};

std::string_view AutoWordSourceName(AutoWordSource source);
std::string_view AutoWordStateName(AutoWordState state);
bool ParseAutoWordSource(std::string_view value, AutoWordSource& out);
bool ParseAutoWordState(std::string_view value, AutoWordState& out);

// Words the host has seen but that no dictionary layer knows, held until they
// are confirmed or rejected. Keyed by (surface, reading).
//
// Persisted as encrypted TSV at path + ".enc", using the LearningStore
// escaping convention:
//
//   # azookey-auto-word-store v1
//   # surface<TAB>reading<TAB>source<TAB>state<TAB>count<TAB>first_seen_epoch<TAB>...
//   azooKey<TAB>あずきー<TAB>mining<TAB>pending<TAB>2<TAB>100<TAB>200<TAB>0
//
// The store owns a mutex: spec section 3-3 has TrendingWordFetcher (M36-B)
// updating it from a worker thread while the dispatcher reads it.
class AutoWordStore {
 public:
  explicit AutoWordStore(std::filesystem::path path, const ByteCrypto* crypto = nullptr);

  // Missing file -> empty store, returns true. Malformed rows are skipped.
  // `retry` is for a Host start only (TransientReadRetry).
  bool Load(TransientReadRetry* retry = nullptr);

  // The saves of this store run one at a time, each in its turn, and write a copy of the table
  // taken once the turn has come: what changed before the turn is in the copy, and what changes
  // during the write waits for the next save. An owner that also holds a lock of its own takes the
  // turn first, since the saves before it may last (learning-data-management-spec section 11.1).
  using SaveTurn = std::unique_lock<std::mutex>;
  [[nodiscard]] SaveTurn TakeSaveTurn() const { return SaveTurn(save_mutex_); }

  // Writes the table whether or not it changed.
  bool Save() const;
  // Writes it only when dirty().
  bool SaveUnsaved() const;
  // Whether a word was added or changed since the last successful save. The words that
  // PrunePending dropped do not count: the next start drops them again.
  bool dirty() const;
  void Reset();
  // Both publish their change only once it is saved, and readers see the table without it until
  // then. A reset also keeps the other writers waiting. A change of state does not: what they
  // record meanwhile stays. Unchanged and Changed both mean that the file holds the state: a word
  // that has it already is saved when something is unsaved.
  bool ResetAndSave() { return ResetAndSave(TakeSaveTurn()); }
  bool ResetAndSave(const SaveTurn& turn);
  AutoWordSaveOutcome SetStateAndSave(const std::string& surface, const std::string& reading,
                                      AutoWordState state) {
    return SetStateAndSave(surface, reading, state, TakeSaveTurn());
  }
  AutoWordSaveOutcome SetStateAndSave(const std::string& surface, const std::string& reading,
                                      AutoWordState state, const SaveTurn& turn);

  // Records one mining observation. A new key is added as Pending; an existing
  // key has its count incremented. A rejected key is ignored entirely, count
  // included, so a word the user turned down is never offered again.
  // Returns true only when this call promoted the word to Confirmed.
  bool Observe(const std::string& surface, const std::string& reading, uint64_t now_epoch,
               uint32_t promote_threshold, bool auto_promote);

  // Bulk import of a downloaded trending list (M36-B). Rejected keys are
  // skipped; a key that already exists as a mined word keeps source Mining,
  // because a local observation outranks a remote list.
  void IngestTrending(const std::vector<AutoWord>& batch, uint64_t now_epoch, bool auto_promote);

  std::vector<AutoWord> ListByState(AutoWordState state) const;
  bool Confirm(const std::string& surface, const std::string& reading);
  bool Reject(const std::string& surface, const std::string& reading);
  // Moves the word to `state` whatever it was before and returns the previous
  // state, or nullopt when the key is absent. This only changes memory; use
  // SetStateAndSave for persistent approval/forget operations.
  std::optional<AutoWordState> SetState(const std::string& surface, const std::string& reading,
                                        AutoWordState state);
  // Moves the word from `expected` to `desired` only if it is still in
  // `expected`. This only changes memory, not a persistence transaction.
  // Returns whether the state was changed.
  bool CompareAndSetState(const std::string& surface, const std::string& reading,
                          AutoWordState expected, AutoWordState desired);

  // Confirmed words for one reading; pending and rejected words never surface.
  std::vector<AutoWord> LookupConfirmed(const std::string& reading) const;

  // Confirmed words whose normalized readings or aliases are nonempty prefixes of this key.
  std::vector<AutoWordPrefixMatch> LookupConfirmedPrefixes(
      std::string_view normalized_reading) const;

  // Drops pending entries older than max_age_sec. Returns how many were removed.
  size_t PrunePending(uint64_t now_epoch, uint64_t max_age_sec);

  size_t Size() const;
  const std::filesystem::path& path() const { return path_; }

  std::vector<AutoWord> All() const;
  // The file text, as Save writes it before encryption.
  std::string SerializeText() const;
  // Replaces the contents with rows parsed from `text`; touches no file.
  // Malformed rows are skipped and make the result false.
  bool LoadText(std::string_view text);
  // True after a failed Load: Save refuses to run.
  bool save_blocked() const;
  // Adds every word of `other`. Merge adds counts and keeps the local state,
  // so an import never revives a rejected word.
  ImportCounts Merge(const AutoWordStore& other, ImportConflictPolicy policy);

 private:
  struct Table {
    using Words = std::map<std::string, AutoWord>;
    using Readings = std::map<std::string, Words, std::less<>>;
    // The original reading and surface remain the word's identity.
    Readings by_reading;
    // Normalized and alias keys that differ from the original reading.
    std::map<std::string, std::set<std::string>, std::less<>> prefix_readings;

    Words& GetOrAddReading(const std::string& reading);
    Readings::iterator EraseReading(Readings::iterator reading);
    void Swap(Table& other) noexcept;
  };
  bool ParseText(std::string_view text, Table& table) const;
  bool SaveInTurn() const;
  bool SaveSnapshot(const Table& table) const;
  static std::string SerializeTable(const Table& table);
  AutoWord* FindLocked(const std::string& surface, const std::string& reading);
  bool SetStateLocked(const std::string& surface, const std::string& reading, AutoWordState state);

  // Lock order: save_mutex_ (the turn), writer mutex_, then table_mutex_. Readers take only the
  // last; encryption, file I/O and snapshot serialization never hold it. Only ResetAndSave and
  // Load hold the writer mutex_ during file I/O.
  mutable std::mutex save_mutex_;
  mutable std::mutex mutex_;
  mutable std::mutex table_mutex_;
  std::filesystem::path path_;
  const ByteCrypto* crypto_;
  bool save_blocked_by_load_failure_{false};
  Table table_;
  // Guarded by table_mutex_: counts the changes of table_, and the value the file holds.
  uint64_t revision_{0};
  mutable uint64_t saved_revision_{0};
};

}  // namespace azookey::learning
