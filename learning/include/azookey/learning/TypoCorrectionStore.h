#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/ImportConflictPolicy.h"

namespace azookey::learning {

inline constexpr std::string_view kTypoCorrectionStoreEscapedTsvHeader =
    "# azookey-typo-correction-tsv escaped=1";

// docs/typo-correction-learning-spec.md section 6: a pair is only applied once
// it has been seen this many times, so a single mis-detected correction never
// reaches the candidate list.
inline constexpr uint32_t kTypoCorrectionDefaultMinCount = 3;

// Section 5-1 leaves the cutoff as an example ("180 days"); it is fixed here so
// Lookup has one definition of "too old to trust".
inline constexpr uint64_t kTypoCorrectionMaxRecordAgeSec = 180ULL * 24 * 60 * 60;

// Section 6 accept filters, in UTF-8 code points rather than bytes.
inline constexpr size_t kTypoCorrectionMinReadingLength = 2;
// Upper bound on a reading the store will consider, in code points. The accept
// filter runs an O(n*m) edit distance, and the readings arrive from the TIP over
// IPC where a frame may carry up to a megabyte: without this cap one crafted
// ObserveTypo could occupy the store's lock for the length of a quadratic scan
// over hundreds of thousands of code points. A mistyped reading is a preedit,
// so anything beyond this is not a typo pair regardless.
inline constexpr size_t kTypoCorrectionMaxReadingLength = 64;
inline constexpr size_t kTypoCorrectionMaxEditDistance = 3;
inline constexpr double kTypoCorrectionEditDistanceRatio = 0.34;

struct TypoCorrectionRecord {
  uint32_t count{};
  uint64_t last_updated_epoch_sec{};
};

struct TypoCorrectionEntry {
  std::string wrong_reading;
  std::string correct_reading;
  TypoCorrectionRecord record;
};

// Frequency table of (wrong reading -> correct reading) pairs observed when the
// user retypes a reading. Persisted as encrypted TSV at path + ".enc" and
// follows the LearningStore separator and escaping convention:
//
//   # azookey-typo-correction-tsv escaped=1
//   wrong_reading<TAB>correct_reading<TAB>count last_updated_epoch
//
// Like LearningStore, the caller serializes reads and writes; the store holds no
// lock of its own.
class TypoCorrectionStore {
 public:
  explicit TypoCorrectionStore(std::filesystem::path path, const ByteCrypto* crypto = nullptr);

  // Counts the pair when it passes the section 6 accept filters. Returns false
  // (recording nothing) for a pair that is out of range.
  bool Observe(const std::string& wrong, const std::string& correct, uint64_t now_epoch_sec);

  // The most frequently observed correct reading for `wrong`, provided its count
  // reached `min_count`. Ties go to the lexicographically smaller reading so the
  // result does not depend on insertion order.
  std::optional<std::string> Lookup(const std::string& wrong,
                                    uint32_t min_count = kTypoCorrectionDefaultMinCount) const;

  // As above, but also ignores records whose last_updated is more than
  // kTypoCorrectionMaxRecordAgeSec behind `now_epoch_sec` (section 5-1). This is
  // the overload the host calls; the two-argument form keeps the spec signature
  // for callers that have no clock.
  std::optional<std::string> Lookup(const std::string& wrong, uint32_t min_count,
                                    uint64_t now_epoch_sec) const;

  // Missing file -> empty store, returns true. Malformed rows are skipped;
  // decrypt or migration failure returns false and blocks Save.
  // `retry` is for a Host start only (TransientReadRetry).
  bool Load(TransientReadRetry* retry = nullptr);
  bool Save() const;
  void Reset();

  size_t size() const;
  std::vector<TypoCorrectionEntry> All() const;
  const std::filesystem::path& path() const { return path_; }

  // The file text, as Save writes it before encryption.
  std::string SerializeText() const;
  // Replaces the contents with rows parsed from `text`; touches no file.
  // Malformed rows are skipped and make the result false.
  bool LoadText(std::string_view text);
  // True after a failed Load: Save refuses to run.
  bool save_blocked() const;
  bool Remove(const std::string& wrong, const std::string& correct);
  // Adds every pair of `other`; Merge adds the counts of a pair on both sides.
  ImportCounts Merge(const TypoCorrectionStore& other, ImportConflictPolicy policy);
  // Sets one pair as given (the typo v2 store writes its pairs back in this
  // format). False, changing nothing, for a pair outside the accept filters or
  // a zero count, which the parser would drop on reload.
  bool Put(const TypoCorrectionEntry& entry);

  // `text` (a v1 file, possibly with appended files) without the rows of the
  // pair, every other byte kept, unparsable rows included. Rows match on their
  // two reading fields, unescaped as the parser would. `removed` reports
  // whether any row was dropped.
  static std::string WithoutPairRows(std::string_view text, const std::string& wrong,
                                     const std::string& correct, bool& removed);

  // Section 5-1: kana occupies three bytes in UTF-8, so both helpers work in
  // code points. Invalid sequences are consumed one byte at a time, matching
  // core's UTF-8 decoding behaviour.
  static size_t Utf8CharLength(std::string_view value);
  static size_t Utf8EditDistance(std::string_view a, std::string_view b);

  // Section 6 accept filters, exposed so the edit-distance policy has one home.
  static bool IsLearnablePair(const std::string& wrong, const std::string& correct);
  static size_t EditDistanceLimit(size_t reading_length);

 private:
  bool ParseText(std::string_view text);

  std::filesystem::path path_;
  const ByteCrypto* crypto_;
  std::map<std::string, std::map<std::string, TypoCorrectionRecord>> table_;
  bool save_blocked_by_load_failure_{false};
};

}  // namespace azookey::learning
