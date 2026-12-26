#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/core/DoubleArrayTrie.h"
#include "azookey/core/LatticeDictionary.h"

namespace {

// The dictionary classes take a path and map it, so the input goes through one anonymous file
// that every run rewrites.
class InputFile {
 public:
  InputFile() : fd_(memfd_create("azdic_fuzzer", MFD_CLOEXEC)) {
    if (fd_ < 0) std::abort();
    path_ = "/proc/self/fd/" + std::to_string(fd_);
  }
  void Write(const std::uint8_t* data, std::size_t size) const {
    if (ftruncate(fd_, 0) != 0) std::abort();
    for (std::size_t done = 0; done < size;) {
      const auto written = pwrite(fd_, data + done, size - done, static_cast<off_t>(done));
      if (written <= 0) std::abort();
      done += static_cast<std::size_t>(written);
    }
  }
  const std::filesystem::path& Path() const { return path_; }

 private:
  int fd_;
  std::filesystem::path path_;
};

// Readings and surfaces of dictbuild/tests/make_fixtures.py, which builds the seed corpus.
constexpr std::string_view kQueries[] = {
    "きょうはいいてんきです", "とうきょう", "にほん", "てんそる", "東京", "天気"};
constexpr std::size_t kMaxResults = 64;

void QueryTrie(const azookey::core::DoubleArrayTrie& trie) {
  std::vector<azookey::core::PrefixMatch> matches;
  std::vector<azookey::core::StaticDictionaryEntry> entries;
  std::vector<azookey::core::StaticEntryRef> refs;
  for (const auto query : kQueries) {
    trie.CommonPrefixSearch(query, kMaxResults, matches);
    for (const auto& match : matches) {
      (void)trie.ReadEntries(match, entries);
      (void)trie.ReadEntryRefs(match, refs);
    }
    trie.PredictiveSearch(query.substr(0, 3), kMaxResults, matches);
    for (const auto& match : matches) (void)trie.ReadEntries(match, entries);
    trie.LookupSurface(query, entries);
  }
  (void)trie.Verify();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static const InputFile file;
  file.Write(data, size);

  // A query can invalidate the dictionary it runs on, so each reader loads its own copy.
  azookey::core::DoubleArrayTrie trie;
  if (!trie.Load(file.Path())) return 0;
  QueryTrie(trie);

  azookey::core::LatticeDictionary lattice;
  azookey::core::DoubleArrayTrie layer;
  if (!lattice.Load(file.Path()) || !layer.Load(file.Path())) return 0;
  const azookey::core::StaticLatticeVocabulary vocabulary(lattice, layer);
  std::vector<azookey::core::LatticeEntry> words;
  for (const auto query : kQueries) {
    (void)lattice.Vocabulary().CommonPrefix(query, words);
    (void)vocabulary.CommonPrefix(query, words);
  }
  return 0;
}
