// The reads of a Host start wait out a momentary conflict on a store file
// (docs/learning-data-management-spec.md section 11.1). No test here sleeps:
// the retry loop asks a hook to wait, and the hook advances a virtual clock and
// releases the file.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <ostream>
#include <random>
#include <string>
#include <vector>

#include "TestByteCrypto.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/PersistenceRetry.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/UserDictionary.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace {

using namespace azookey::learning;
using std::chrono::milliseconds;

constexpr uint64_t kNow = 1'700'000'000;

const test::TestByteCrypto kCrypto{};

// Virtual time that moves only when the retry loop waits.
struct VirtualRetry {
  VirtualRetry() {
    retry.now = [this] { return current; };
    retry.sleep = [this](std::chrono::steady_clock::duration duration) {
      current += duration;
      ++waits;
      if (on_wait) on_wait();
    };
  }
  VirtualRetry(const VirtualRetry&) = delete;
  VirtualRetry& operator=(const VirtualRetry&) = delete;

  std::chrono::steady_clock::time_point current;
  size_t waits = 0;
  std::function<void()> on_wait;
  TransientReadRetry retry;
};

struct Loaded {
  bool ok;
  bool blocked;
  size_t rows;
  bool saved;
};

struct StoreCase {
  std::string name;
  // The logical path of the file the load depends on.
  std::function<std::filesystem::path(const std::filesystem::path&)> file;
  std::function<void(const std::filesystem::path&)> seed;
  // Loads, then tries to save.
  std::function<Loaded(const std::filesystem::path&, TransientReadRetry*)> load;
};

void PrintTo(const StoreCase& store, std::ostream* out) { *out << store.name; }

Loaded LoadLearning(const std::filesystem::path& root, TransientReadRetry* retry) {
  LearningStore store(root / "learning.tsv", &kCrypto);
  const bool ok = store.Load(retry);
  return {ok, store.save_blocked(), store.size(), store.Save()};
}

Loaded LoadTypo(const std::filesystem::path& root, TransientReadRetry* retry) {
  TypoLearningStore store(root / "typo_corrections.tsv", &kCrypto);
  const bool ok = store.Load(kNow, retry).mode == TypoLearningMode::V2;
  return {ok, store.save_blocked(), store.ReadingPairs().size(), store.Save(kNow)};
}

void SeedTypoV1(const std::filesystem::path& root) {
  ASSERT_TRUE(WriteProtectedText(root / "typo_corrections.tsv",
                                 std::string(kTypoCorrectionStoreEscapedTsvHeader) +
                                     "\nこんちには\tこんにちは\t3 1700000000\n",
                                 kCrypto));
}

std::vector<StoreCase> StoreCases() {
  return {
      {"Learning", [](const auto& root) { return LearningStoreV2PathFor(root / "learning.tsv"); },
       [](const auto& root) {
         LearningStore store(root / "learning.tsv", &kCrypto);
         store.Observe("よみ", "表記", 1, kNow);
         ASSERT_TRUE(store.Save());
       },
       LoadLearning},
      {"LearningM7", [](const auto& root) { return root / "learning.tsv"; },
       [](const auto& root) {
         ASSERT_TRUE(WriteProtectedText(
             root / "learning.tsv",
             std::string(kLearningStoreEscapedTsvHeader) + "\nよみ\t表記\t2 1700000000\n",
             kCrypto));
       },
       LoadLearning},
      {"UserDictionary", [](const auto& root) { return root / "user_dict.json"; },
       [](const auto& root) {
         UserDictionary dictionary(root / "user_dict.json", &kCrypto);
         UserWord word;
         word.word = "表記";
         word.ruby = "よみ";
         ASSERT_TRUE(dictionary.Add(word));
         ASSERT_TRUE(dictionary.Save());
       },
       [](const auto& root, TransientReadRetry* retry) {
         UserDictionary dictionary(root / "user_dict.json", &kCrypto);
         const bool ok = dictionary.Load(retry);
         return Loaded{ok, dictionary.save_blocked(), dictionary.Size(), dictionary.Save()};
       }},
      {"TypoV2", [](const auto& root) { return root / std::string(kTypoLearningV2FileName); },
       [](const auto& root) {
         SeedTypoV1(root);
         ASSERT_TRUE(LoadTypo(root, nullptr).ok);
       },
       LoadTypo},
      {"TypoV1", [](const auto& root) { return root / "typo_corrections.tsv"; }, SeedTypoV1,
       LoadTypo},
      {"TypoV1Backup",
       [](const auto& root) {
         return TypoLearningPathsFor(root / "typo_corrections.tsv").v1_backup;
       },
       [](const auto& root) {
         SeedTypoV1(root);
         const auto paths = TypoLearningPathsFor(root / "typo_corrections.tsv");
         std::filesystem::rename(EncryptedPathFor(paths.v1_store),
                                 EncryptedPathFor(paths.v1_backup));
       },
       LoadTypo},
      {"AutoWord", [](const auto& root) { return root / "auto_words.tsv"; },
       [](const auto& root) {
         AutoWordStore store(root / "auto_words.tsv", &kCrypto);
         store.Observe("語", "ご", kNow, 2, false);
         ASSERT_TRUE(store.Save());
       },
       [](const auto& root, TransientReadRetry* retry) {
         AutoWordStore store(root / "auto_words.tsv", &kCrypto);
         const bool ok = store.Load(retry);
         return Loaded{ok, store.save_blocked(), store.Size(), store.Save()};
       }},
  };
}

class StoreFilesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<unsigned> sequence{0};
    const auto temp = std::filesystem::temp_directory_path();
    do {
      root_ = temp / ("azr_" + std::to_string(std::random_device{}()) + "_" +
                      std::to_string(sequence.fetch_add(1)));
    } while (!std::filesystem::create_directory(root_));
  }
  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
  }

  // Every file under the root with its bytes.
  std::map<std::string, std::string> Files() const {
    std::map<std::string, std::string> files;
    for (const auto& entry : std::filesystem::directory_iterator(root_)) {
      std::ifstream in(entry.path(), std::ios::binary);
      files[entry.path().filename().string()] =
          std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    return files;
  }

  void ExpectBlocked(const Loaded& loaded) const {
    EXPECT_FALSE(loaded.ok);
    EXPECT_TRUE(loaded.blocked);
    EXPECT_EQ(loaded.rows, 0u);
    EXPECT_FALSE(loaded.saved);
  }

  std::filesystem::path root_;
};

class StoreLoadRetryTest : public StoreFilesTest, public ::testing::WithParamInterface<StoreCase> {
 protected:
  std::filesystem::path Encrypted() const { return EncryptedPathFor(GetParam().file(root_)); }
};

INSTANTIATE_TEST_SUITE_P(Stores, StoreLoadRetryTest, ::testing::ValuesIn(StoreCases()),
                         [](const auto& param) { return param.param.name; });

#ifdef _WIN32
class Handle {
 public:
  Handle(const std::filesystem::path& path, DWORD access, DWORD sharing)
      : handle_(CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr)) {}
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  ~Handle() { Close(); }
  bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }
  HANDLE get() const { return handle_; }
  void Close() {
    if (valid()) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
  }

 private:
  HANDLE handle_ = INVALID_HANDLE_VALUE;
};

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

TEST_P(StoreLoadRetryTest, AFileReleasedDuringTheLoadIsRead) {
  GetParam().seed(root_);
  Handle holder(Encrypted(), GENERIC_READ, 0);
  ASSERT_TRUE(holder.valid());
  VirtualRetry timing;
  timing.on_wait = [&] {
    if (timing.waits == 2) holder.Close();
  };

  const auto loaded = GetParam().load(root_, &timing.retry);

  EXPECT_TRUE(loaded.ok);
  EXPECT_FALSE(loaded.blocked);
  EXPECT_EQ(loaded.rows, 1u);
  EXPECT_TRUE(loaded.saved);
  EXPECT_EQ(timing.waits, 2u);
  EXPECT_EQ(timing.retry.remaining, kTransientFileRetryBudget - milliseconds(20));
}

TEST_P(StoreLoadRetryTest, ALockedByteRangeReleasedDuringTheLoadIsRead) {
  GetParam().seed(root_);
  Handle holder(Encrypted(), GENERIC_READ, kShareAll);
  ASSERT_TRUE(holder.valid());
  OVERLAPPED start{};
  ASSERT_TRUE(LockFileEx(holder.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                         MAXDWORD, 0, &start));
  VirtualRetry timing;
  timing.on_wait = [&] { holder.Close(); };

  const auto loaded = GetParam().load(root_, &timing.retry);

  EXPECT_TRUE(loaded.ok);
  EXPECT_FALSE(loaded.blocked);
  EXPECT_EQ(loaded.rows, 1u);
  EXPECT_EQ(timing.waits, 1u);
}

TEST_P(StoreLoadRetryTest, AFileHeldPastTheAllowanceBlocksSavingAndKeepsEveryFile) {
  GetParam().seed(root_);
  const auto before = Files();
  Handle holder(Encrypted(), GENERIC_READ, 0);
  ASSERT_TRUE(holder.valid());
  VirtualRetry timing;

  ExpectBlocked(GetParam().load(root_, &timing.retry));

  EXPECT_EQ(timing.current.time_since_epoch(), kTransientFileRetryBudget);
  EXPECT_EQ(timing.retry.remaining, milliseconds::zero());
  holder.Close();
  EXPECT_EQ(Files(), before);
}

TEST_P(StoreLoadRetryTest, WithoutAnAllowanceAHeldFileFailsTheLoad) {
  GetParam().seed(root_);
  const auto before = Files();
  Handle holder(Encrypted(), GENERIC_READ, 0);
  ASSERT_TRUE(holder.valid());

  ExpectBlocked(GetParam().load(root_, nullptr));

  holder.Close();
  EXPECT_EQ(Files(), before);
}

// An empty store must not replace a file that was there when the load began.
TEST_P(StoreLoadRetryTest, AFileThatDisappearsWhileRefusedIsNotTakenAsMissing) {
  GetParam().seed(root_);
  const auto path = Encrypted();
  Handle deleter(path, DELETE, kShareAll);
  Handle holder(path, GENERIC_READ, kShareAll);
  ASSERT_TRUE(deleter.valid());
  ASSERT_TRUE(holder.valid());
  // The name stays, refusing every open, until the last handle closes.
  FILE_DISPOSITION_INFO disposition{TRUE};
  ASSERT_TRUE(SetFileInformationByHandle(deleter.get(), FileDispositionInfo, &disposition,
                                         sizeof(disposition)));
  deleter.Close();
  VirtualRetry timing;
  timing.on_wait = [&] { holder.Close(); };

  ExpectBlocked(GetParam().load(root_, &timing.retry));

  EXPECT_EQ(timing.waits, 1u);
  EXPECT_FALSE(std::filesystem::exists(path));
}

using StoreLoadRetryAllStoresTest = StoreFilesTest;

TEST_F(StoreLoadRetryAllStoresTest, APlaintextStoreReleasedDuringTheLoadIsReadAndMigrated) {
  const auto path = root_ / "learning.tsv";
  {
    std::ofstream out(path, std::ios::binary);
    out << kLearningStoreEscapedTsvHeader << "\nよみ\t表記\t2 1700000000\n";
  }
  Handle holder(path, GENERIC_READ, 0);
  ASSERT_TRUE(holder.valid());
  VirtualRetry timing;
  timing.on_wait = [&] { holder.Close(); };

  const auto loaded = LoadLearning(root_, &timing.retry);

  EXPECT_TRUE(loaded.ok);
  EXPECT_EQ(loaded.rows, 1u);
  EXPECT_EQ(timing.waits, 1u);
  EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(StoreLoadRetryAllStoresTest, HeldStoresShareOneAllowance) {
  std::vector<std::filesystem::path> roots;
  std::vector<std::unique_ptr<Handle>> holders;
  const auto stores = StoreCases();
  for (const auto& store : stores) {
    roots.push_back(root_ / store.name);
    ASSERT_TRUE(std::filesystem::create_directory(roots.back()));
    store.seed(roots.back());
    holders.push_back(
        std::make_unique<Handle>(EncryptedPathFor(store.file(roots.back())), GENERIC_READ, 0));
    ASSERT_TRUE(holders.back()->valid());
  }
  VirtualRetry timing;

  for (size_t i = 0; i < stores.size(); ++i) {
    SCOPED_TRACE(stores[i].name);
    ExpectBlocked(stores[i].load(roots[i], &timing.retry));
  }

  EXPECT_EQ(timing.current.time_since_epoch(), kTransientFileRetryBudget);
}
#endif

TEST_P(StoreLoadRetryTest, AMissingFileLoadsAsEmptyWithoutWaiting) {
  VirtualRetry timing;
  const auto loaded = GetParam().load(root_, &timing.retry);
  EXPECT_FALSE(loaded.blocked);
  EXPECT_EQ(loaded.rows, 0u);
  EXPECT_TRUE(loaded.saved);
  EXPECT_EQ(timing.waits, 0u);
  EXPECT_EQ(timing.retry.remaining, kTransientFileRetryBudget);
}

TEST_P(StoreLoadRetryTest, UndecipherableDataBlocksSavingWithoutWaiting) {
  GetParam().seed(root_);
  {
    std::ofstream out(Encrypted(), std::ios::binary | std::ios::trunc);
    out << "not a ciphertext";
  }
  // A plaintext beside it is not read instead.
  if (GetParam().name != "TypoV1Backup") {
    std::ofstream out(GetParam().file(root_), std::ios::binary);
    out << "よみ\t平文\t9 1700000000\n";
  }
  const auto before = Files();
  VirtualRetry timing;

  ExpectBlocked(GetParam().load(root_, &timing.retry));

  EXPECT_EQ(timing.waits, 0u);
  EXPECT_EQ(Files(), before);
}

TEST_P(StoreLoadRetryTest, AnOrphanBackupBlocksSavingWithoutWaiting) {
  auto backup = GetParam().file(root_);
  backup += ".bak";
  {
    std::ofstream out(backup, std::ios::binary);
    out << "rows";
  }
  const auto before = Files();
  VirtualRetry timing;

  const auto loaded = GetParam().load(root_, &timing.retry);

  EXPECT_EQ(timing.waits, 0u);
  if (GetParam().name == "TypoV1") {
    // Only for the v1 typo store, a lone backup counts as missing (typo spec 12.8).
    EXPECT_TRUE(loaded.ok);
    EXPECT_FALSE(loaded.blocked);
    EXPECT_TRUE(loaded.saved);
    return;
  }
  ExpectBlocked(loaded);
  EXPECT_EQ(Files(), before);
}

}  // namespace
