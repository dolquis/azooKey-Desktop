#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "HeldSaveCrypto.h"
#include "TestByteCrypto.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/DpapiCrypto.h"

namespace {

using azookey::learning::AutoWord;
using azookey::learning::AutoWordSource;
using azookey::learning::AutoWordState;
using azookey::learning::AutoWordStore;

constexpr uint64_t kNow = 1'700'000'000;
constexpr uint64_t kDay = 24 * 60 * 60;

class ScopedTempDirectory {
 public:
  ScopedTempDirectory() {
    const auto base = std::filesystem::temp_directory_path();
#ifdef _WIN32
    const auto process_id = _getpid();
#else
    const auto process_id = getpid();
#endif
    for (int attempt = 0; attempt < 16; ++attempt) {
      path_ = base / ("azookey_auto_word_fixture_" + std::to_string(process_id) + "_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      "_" + std::to_string(next_id_++));
      if (std::filesystem::create_directory(path_)) return;
    }
    throw std::runtime_error("Could not create a unique auto-word test directory");
  }

  ~ScopedTempDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  ScopedTempDirectory(const ScopedTempDirectory&) = delete;
  ScopedTempDirectory& operator=(const ScopedTempDirectory&) = delete;
  std::filesystem::path File(const char* name) const { return path_ / name; }

 private:
  std::filesystem::path path_;
  static inline std::atomic<uint64_t> next_id_{0};
};

class BlockingSaveCrypto final : public azookey::learning::ByteCrypto {
 public:
  explicit BlockingSaveCrypto(bool save_succeeds) : save_succeeds_(save_succeeds) {}

  mutable std::atomic<bool> block_next{false};
  mutable std::promise<void> entered;
  std::promise<void> release;

  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    if (block_next.exchange(false)) {
      entered.set_value();
      released_.wait();
      if (!save_succeeds_) return false;
    }
    return crypto_.Encrypt(plain, cipher);
  }

  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    return crypto_.Decrypt(cipher, plain);
  }

 private:
  const bool save_succeeds_;
  std::shared_future<void> released_{release.get_future().share()};
  azookey::learning::test::TestByteCrypto crypto_;
};

std::filesystem::path TempPath(const char* name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  std::filesystem::remove(azookey::learning::EncryptedPathFor(path), ec);
  auto backup = path;
  backup += ".bak";
  std::filesystem::remove(backup, ec);
  return path;
}

void WriteFile(const std::filesystem::path& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
}

}  // namespace

TEST(AutoWordStoreTest, ObserveAddsPendingThenCountsRepeats) {
  AutoWordStore store(TempPath("azookey_auto_word_observe.tsv"),
                      &azookey::learning::test::Crypto());

  EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow, 3, false));
  EXPECT_EQ(store.Size(), 1u);
  auto pending = store.ListByState(AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].count, 1u);
  EXPECT_EQ(pending[0].source, AutoWordSource::Mining);
  EXPECT_EQ(pending[0].first_seen_epoch, kNow);

  EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow + 10, 3, false));
  pending = store.ListByState(AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].count, 2u);
  // first_seen is when the word appeared; last_seen tracks the latest sighting.
  EXPECT_EQ(pending[0].first_seen_epoch, kNow);
  EXPECT_EQ(pending[0].last_seen_epoch, kNow + 10);
}

TEST(AutoWordStoreTest, StateAndResetTransactionsRestoreMemoryOnSaveFailure) {
  ScopedTempDirectory temp;
  class FailEncryption final : public azookey::learning::ByteCrypto {
   public:
    bool Encrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override {
      return false;
    }
    bool Decrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override {
      return false;
    }
  } crypto;
  AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
  store.Observe("語", "ご", kNow, 2, false);
  const auto before = store.SerializeText();
  EXPECT_EQ(store.SetStateAndSave("なし", "なし", AutoWordState::Confirmed),
            azookey::learning::AutoWordSaveOutcome::NotFound);
  // The observation is not saved, so even the state it already has needs a write.
  EXPECT_EQ(store.SetStateAndSave("語", "ご", AutoWordState::Pending),
            azookey::learning::AutoWordSaveOutcome::SaveFailed);
  EXPECT_EQ(store.SerializeText(), before);
  EXPECT_EQ(store.SetStateAndSave("語", "ご", AutoWordState::Rejected),
            azookey::learning::AutoWordSaveOutcome::SaveFailed);
  EXPECT_EQ(store.SerializeText(), before);
  EXPECT_FALSE(store.ResetAndSave());
  EXPECT_EQ(store.SerializeText(), before);
}

TEST(AutoWordStoreTest, FailedTransactionsCannotUndoConcurrentApproval) {
  ScopedTempDirectory temp;
  class BlockingFailure final : public azookey::learning::ByteCrypto {
   public:
    mutable std::atomic<bool> fail_next{false};
    mutable std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released{release.get_future().share()};
    bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
      if (fail_next.exchange(false)) {
        entered.set_value();
        released.wait();
        return false;
      }
      return crypto_.Encrypt(plain, cipher);
    }
    bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
      return crypto_.Decrypt(cipher, plain);
    }

   private:
    azookey::learning::test::TestByteCrypto crypto_;
  } crypto;
  AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
  for (const bool reset : {false, true}) {
    store.Reset();
    store.Observe("語", "ご", kNow, 2, false);
    ASSERT_TRUE(store.Save());
    crypto.entered = std::promise<void>();
    crypto.release = std::promise<void>();
    crypto.released = crypto.release.get_future().share();
    auto entered = crypto.entered.get_future();
    crypto.fail_next = true;
    auto failure = std::async(std::launch::async, [&] {
      return reset ? !store.ResetAndSave()
                   : store.SetStateAndSave("語", "ご", AutoWordState::Rejected) ==
                         azookey::learning::AutoWordSaveOutcome::SaveFailed;
    });
    if (entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      crypto.release.set_value();
      failure.wait();
      FAIL() << "Transaction did not reach the encryption barrier";
    }
    std::promise<void> attempted;
    auto started = attempted.get_future();
    auto approval = std::async(std::launch::async, [&] {
      attempted.set_value();
      return store.SetStateAndSave("語", "ご", AutoWordState::Confirmed);
    });
    const auto approval_started = started.wait_for(std::chrono::seconds(5));
    const auto pending = approval.wait_for(std::chrono::milliseconds(50));
    crypto.release.set_value();
    EXPECT_EQ(approval_started, std::future_status::ready);
    EXPECT_EQ(pending, std::future_status::timeout);
    EXPECT_TRUE(failure.get());
    EXPECT_EQ(approval.get(), azookey::learning::AutoWordSaveOutcome::Changed);
    EXPECT_EQ(store.LookupConfirmed("ご").size(), 1u);
    AutoWordStore reloaded(store.path(), &crypto);
    ASSERT_TRUE(reloaded.Load());
    EXPECT_EQ(reloaded.SerializeText(), store.SerializeText());
  }
}

TEST(AutoWordStoreTest, LookupDuringPersistenceReadsLastPublishedTable) {
  // Save, state replacement and reset must all leave reads independent of the
  // encryption/file-write transaction, on both success and failure.
  for (const int operation : {0, 1, 2}) {
    for (const bool succeeds : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "operation=" << operation << ", success=" << succeeds);
      ScopedTempDirectory temp;
      BlockingSaveCrypto crypto(succeeds);
      AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
      ASSERT_TRUE(store.Observe("語", "ご", kNow, 1, true));
      ASSERT_TRUE(store.Save());
      const auto before = store.SerializeText();
      auto entered = crypto.entered.get_future();
      crypto.block_next = true;
      auto save = std::async(std::launch::async, [&] {
        if (operation == 0) return store.Save();
        if (operation == 1) {
          return store.SetStateAndSave("語", "ご", AutoWordState::Rejected) ==
                 azookey::learning::AutoWordSaveOutcome::Changed;
        }
        return store.ResetAndSave();
      });
      if (entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        crypto.release.set_value();
        save.wait();
        FAIL() << "Save did not reach the encryption barrier";
      }
      auto lookup = std::async(std::launch::async, [&] { return store.LookupConfirmed("ご"); });
      const auto readable = lookup.wait_for(std::chrono::seconds(1));
      // Always release the writer before an assertion can leave this scope.
      crypto.release.set_value();
      EXPECT_EQ(readable, std::future_status::ready);
      const auto confirmed = lookup.get();
      ASSERT_EQ(confirmed.size(), 1u);
      EXPECT_EQ(confirmed.front().surface, "語");
      EXPECT_EQ(confirmed.front().state, AutoWordState::Confirmed);
      EXPECT_EQ(save.get(), succeeds);
      if (!succeeds || operation == 0) {
        EXPECT_EQ(store.SerializeText(), before);
        EXPECT_EQ(store.LookupConfirmed("ご").size(), 1u);
      } else {
        EXPECT_TRUE(store.LookupConfirmed("ご").empty());
      }
      AutoWordStore reloaded(store.path(), &crypto);
      ASSERT_TRUE(reloaded.Load());
      EXPECT_EQ(reloaded.SerializeText(), store.SerializeText());
    }
  }
}

TEST(AutoWordStoreTest, SuccessfulTransactionsDoNotOverwriteWaitingWriters) {
  for (const bool reset : {false, true}) {
    SCOPED_TRACE(::testing::Message() << "reset=" << reset);
    ScopedTempDirectory temp;
    BlockingSaveCrypto crypto(true);
    AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
    ASSERT_TRUE(store.Observe("語", "ご", kNow, 1, true));
    store.Observe("承認", "しょうにん", kNow, 2, false);
    ASSERT_TRUE(store.Save());
    auto entered = crypto.entered.get_future();
    crypto.block_next = true;
    auto transaction = std::async(std::launch::async, [&] {
      return reset ? store.ResetAndSave()
                   : store.SetStateAndSave("語", "ご", AutoWordState::Rejected) ==
                         azookey::learning::AutoWordSaveOutcome::Changed;
    });
    if (entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      crypto.release.set_value();
      transaction.wait();
      FAIL() << "Transaction did not reach the encryption barrier";
    }
    std::promise<void> attempted;
    auto started = attempted.get_future();
    auto update = std::async(std::launch::async, [&] {
      attempted.set_value();
      if (reset) {
        store.Observe("承認", "しょうにん", kNow, 2, false);
      }
      return store.SetStateAndSave("承認", "しょうにん", AutoWordState::Confirmed);
    });
    const auto update_started = started.wait_for(std::chrono::seconds(5));
    const auto waiting = update.wait_for(std::chrono::milliseconds(50));
    crypto.release.set_value();
    EXPECT_EQ(update_started, std::future_status::ready);
    EXPECT_EQ(waiting, std::future_status::timeout);
    EXPECT_TRUE(transaction.get());
    EXPECT_EQ(update.get(), azookey::learning::AutoWordSaveOutcome::Changed);
    EXPECT_TRUE(store.LookupConfirmed("ご").empty());
    EXPECT_EQ(store.LookupConfirmed("しょうにん").size(), 1u);
    EXPECT_EQ(store.Size(), reset ? 1u : 2u);
    AutoWordStore reloaded(store.path(), &crypto);
    ASSERT_TRUE(reloaded.Load());
    EXPECT_EQ(reloaded.SerializeText(), store.SerializeText());
  }
}

// learning-data-management-spec section 11.1 (DEV-2888): a save holds up no observation, and what
// came during it stays unsaved, also when it is a change of state that only the save publishes.
TEST(AutoWordStoreTest, ObservationsDuringASaveWaitForTheNextOne) {
  using azookey::learning::AutoWordSaveOutcome;
  using azookey::learning::test::HeldSaveCrypto;
  for (const bool changes_state : {false, true}) {
    for (const auto end :
         {HeldSaveCrypto::End::Succeeds, HeldSaveCrypto::End::Fails, HeldSaveCrypto::End::Throws}) {
      SCOPED_TRACE(::testing::Message() << changes_state << " " << static_cast<int>(end));
      const bool saves = end == HeldSaveCrypto::End::Succeeds;
      ScopedTempDirectory temp;
      HeldSaveCrypto crypto;
      AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
      store.Observe("語", "ご", kNow, 3, false);
      EXPECT_TRUE(store.dirty());
      crypto.HoldNext(end);
      std::future<bool> saving;
      std::future<void> observing;
      {
        const azookey::learning::test::ReleaseOnExit release{crypto};
        saving = std::async(std::launch::async, [&] {
          try {
            if (!changes_state) return store.SaveUnsaved();
            return store.SetStateAndSave("語", "ご", AutoWordState::Confirmed) ==
                   AutoWordSaveOutcome::Changed;
          } catch (const std::runtime_error&) {
            return false;
          }
        });
        ASSERT_TRUE(crypto.WaitUntilHeld());
        observing = std::async(std::launch::async, [&] {
          store.Observe("語", "ご", kNow + 1, 3, false);
          store.Observe("承認", "しょうにん", kNow + 1, 3, false);
        });
        EXPECT_EQ(observing.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), 0u) << "not saved yet";
      }
      EXPECT_EQ(saving.get(), saves);
      observing.get();
      EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), changes_state && saves);
      EXPECT_EQ(store.Size(), 2u);
      EXPECT_TRUE(store.dirty());

      EXPECT_TRUE(store.SaveUnsaved());
      EXPECT_FALSE(store.dirty());
      AutoWordStore reloaded(store.path(), &crypto);
      ASSERT_TRUE(reloaded.Load());
      EXPECT_FALSE(reloaded.dirty());
      EXPECT_EQ(reloaded.SerializeText(), store.SerializeText());
      const auto words = reloaded.All();
      EXPECT_EQ(std::count_if(words.begin(), words.end(),
                              [](const auto& word) { return word.count == 2; }),
                1);
    }
  }
}

// A word that has the state already may have it from a commit or an import whose save is still to
// come, so the answer waits for the file too (auto-word-registration-spec section 7-1).
TEST(AutoWordStoreTest, AnUnchangedStateIsSavedWhenItIsNot) {
  using azookey::learning::AutoWordSaveOutcome;
  using azookey::learning::test::HeldSaveCrypto;
  for (const auto state : {AutoWordState::Confirmed, AutoWordState::Rejected}) {
    SCOPED_TRACE(static_cast<int>(state));
    ScopedTempDirectory temp;
    HeldSaveCrypto crypto;
    AutoWordStore source(temp.File("source.tsv"), &crypto);
    source.Observe("語", "ご", kNow, 3, false);
    ASSERT_TRUE(source.SetState("語", "ご", state));
    AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
    store.Merge(source, azookey::learning::ImportConflictPolicy::Merge);

    crypto.EndOthers(HeldSaveCrypto::End::Fails);
    EXPECT_EQ(store.SetStateAndSave("語", "ご", state), AutoWordSaveOutcome::SaveFailed);
    EXPECT_TRUE(store.dirty());
    EXPECT_EQ(store.ListByState(state).size(), 1u);

    crypto.EndOthers(HeldSaveCrypto::End::Succeeds);
    EXPECT_EQ(store.SetStateAndSave("語", "ご", state), AutoWordSaveOutcome::Unchanged);
    EXPECT_FALSE(store.dirty());
    AutoWordStore reloaded(store.path(), &crypto);
    ASSERT_TRUE(reloaded.Load());
    EXPECT_EQ(reloaded.ListByState(state).size(), 1u);

    const auto saves = crypto.saves();
    EXPECT_EQ(store.SetStateAndSave("語", "ご", state), AutoWordSaveOutcome::Unchanged);
    EXPECT_EQ(crypto.saves(), saves);
  }
}

// Only a change of the words asks for a save. What the pruning of a start dropped does not: a Host
// that never serves must not replace the file (section 11.1).
TEST(AutoWordStoreTest, OnlyChangesAreUnsaved) {
  ScopedTempDirectory temp;
  const azookey::learning::test::HeldSaveCrypto crypto;
  AutoWordStore store(temp.File("auto_words.tsv"), &crypto);
  EXPECT_TRUE(store.SaveUnsaved());
  EXPECT_EQ(crypto.saves(), 0u);
  store.Observe("語", "ご", kNow, 3, false);
  store.Observe("承認", "しょうにん", kNow, 1, true);
  ASSERT_TRUE(store.SaveUnsaved());
  EXPECT_EQ(crypto.saves(), 1u);
  EXPECT_EQ(store.PrunePending(kNow + 100 * kDay, 90 * kDay), 1u);
  EXPECT_FALSE(store.dirty());
  EXPECT_TRUE(store.SaveUnsaved());
  EXPECT_EQ(crypto.saves(), 1u);

  const auto becomes_unsaved = [&](const auto& change) {
    change();
    EXPECT_TRUE(store.dirty());
    EXPECT_TRUE(store.SaveUnsaved());
    EXPECT_FALSE(store.dirty());
  };
  becomes_unsaved([&] { store.IngestTrending({{"流行", "りゅうこう"}}, kNow, false); });
  becomes_unsaved([&] { EXPECT_TRUE(store.Confirm("流行", "りゅうこう")); });
  becomes_unsaved([&] { EXPECT_TRUE(store.Reject("流行", "りゅうこう")); });
  becomes_unsaved(
      [&] { EXPECT_TRUE(store.SetState("流行", "りゅうこう", AutoWordState::Pending)); });
  becomes_unsaved([&] {
    EXPECT_TRUE(store.CompareAndSetState("流行", "りゅうこう", AutoWordState::Pending,
                                         AutoWordState::Rejected));
  });
  AutoWordStore other(temp.File("other.tsv"), &crypto);
  ASSERT_TRUE(other.LoadText(store.SerializeText()));
  becomes_unsaved([&] { store.Merge(other, azookey::learning::ImportConflictPolicy::Merge); });

  // A rejected word takes nothing, so nothing is left to save.
  EXPECT_FALSE(store.Observe("流行", "りゅうこう", kNow + 1, 1, true));
  store.IngestTrending({{"流行", "りゅうこう"}}, kNow + 1, true);
  store.Merge(other, azookey::learning::ImportConflictPolicy::KeepBoth);
  EXPECT_FALSE(store.dirty());
  EXPECT_TRUE(store.ResetAndSave());
  EXPECT_FALSE(store.dirty());
}

TEST(AutoWordStoreTest, ConfirmModeNeverPromotesAutomatically) {
  AutoWordStore store(TempPath("azookey_auto_word_confirm_mode.tsv"),
                      &azookey::learning::test::Crypto());

  // auto_promote = false is registrationMode "confirm": the threshold is never
  // consulted, however many times the word is typed.
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow, 3, false));
  }
  EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), 0u);
  ASSERT_EQ(store.ListByState(AutoWordState::Pending).size(), 1u);
  EXPECT_EQ(store.ListByState(AutoWordState::Pending)[0].count, 10u);
}

TEST(AutoWordStoreTest, AutoModePromotesAtTheThreshold) {
  AutoWordStore store(TempPath("azookey_auto_word_auto_mode.tsv"),
                      &azookey::learning::test::Crypto());

  EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow, 3, true));
  EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow, 3, true));
  EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), 0u);

  // count == threshold promotes; the call that promotes returns true.
  EXPECT_TRUE(store.Observe("あずきー", "あずきー", kNow, 3, true));
  EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), 1u);
  EXPECT_EQ(store.ListByState(AutoWordState::Pending).size(), 0u);

  // Already confirmed: a further sighting is not a second promotion.
  EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow, 3, true));
}

TEST(AutoWordStoreTest, RejectedWordsAreNeverOfferedAgain) {
  AutoWordStore store(TempPath("azookey_auto_word_rejected.tsv"),
                      &azookey::learning::test::Crypto());
  store.Observe("あずきー", "あずきー", kNow, 3, false);
  ASSERT_TRUE(store.Reject("あずきー", "あずきー"));

  // The count does not move either, so it cannot climb back over a threshold.
  const auto before = store.ListByState(AutoWordState::Rejected);
  ASSERT_EQ(before.size(), 1u);
  for (int i = 0; i < 5; ++i) {
    EXPECT_FALSE(store.Observe("あずきー", "あずきー", kNow, 1, true));
  }
  const auto after = store.ListByState(AutoWordState::Rejected);
  ASSERT_EQ(after.size(), 1u);
  EXPECT_EQ(after[0].count, before[0].count);
  EXPECT_EQ(store.ListByState(AutoWordState::Pending).size(), 0u);
  EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), 0u);
  // The record is kept rather than erased; that record is what blocks re-mining.
  EXPECT_EQ(store.Size(), 1u);
}

TEST(AutoWordStoreTest, ConfirmRejectAndLookupConfirmed) {
  AutoWordStore store(TempPath("azookey_auto_word_states.tsv"), &azookey::learning::test::Crypto());
  store.Observe("あずきー", "あずきー", kNow, 3, false);
  store.Observe("あずきー社", "あずきー", kNow, 3, false);

  // Pending words never reach candidate lookup.
  EXPECT_EQ(store.LookupConfirmed("あずきー").size(), 0u);

  EXPECT_TRUE(store.Confirm("あずきー", "あずきー"));
  // Confirming twice reports "nothing changed".
  EXPECT_FALSE(store.Confirm("あずきー", "あずきー"));
  // An unknown key cannot be resolved.
  EXPECT_FALSE(store.Confirm("しらないご", "しらないご"));

  const auto confirmed = store.LookupConfirmed("あずきー");
  ASSERT_EQ(confirmed.size(), 1u);
  EXPECT_EQ(confirmed[0].surface, "あずきー");
}

TEST(AutoWordStoreTest, LookupConfirmedPrefixesReturnsAllMatchingLengths) {
  AutoWordStore store(TempPath("azookey_auto_word_prefixes.tsv"),
                      &azookey::learning::test::Crypto());
  store.Observe("阿頭", "あず", kNow, 1, true);
  store.Observe("阿頭季", "アズキ", kNow, 1, true);
  store.Observe("小豆", "あずき", kNow, 1, true);
  store.Observe("小豆期", "あずき", kNow, 1, false);
  store.Observe("小豆木", "あずき", kNow, 1, true);
  ASSERT_TRUE(store.Reject("小豆木", "あずき"));
  ASSERT_TRUE(store.LoadText(store.SerializeText()));

  EXPECT_TRUE(store.LookupConfirmedPrefixes("").empty());
  EXPECT_TRUE(store.LookupConfirmedPrefixes("あ").empty());
  const auto short_matches = store.LookupConfirmedPrefixes("あず");
  ASSERT_EQ(short_matches.size(), 1u);
  EXPECT_EQ(short_matches.front().surface, "阿頭");
  EXPECT_EQ(short_matches.front().key_bytes, std::string_view("あず").size());

  const auto matches = store.LookupConfirmedPrefixes("あずきです");
  ASSERT_EQ(matches.size(), 3u);
  EXPECT_EQ(matches[0].surface, "阿頭");
  EXPECT_EQ(matches[1].surface, "小豆");
  EXPECT_EQ(matches[2].surface, "阿頭季");
  EXPECT_EQ(matches[1].key_bytes, std::string_view("あずき").size());
  EXPECT_EQ(matches[2].key_bytes, std::string_view("あずき").size());
  // Normalization is for the lattice lookup. Exact lookup still uses the original key.
  ASSERT_EQ(store.LookupConfirmed("あずき").size(), 1u);
  ASSERT_EQ(store.LookupConfirmed("アズキ").size(), 1u);
  EXPECT_TRUE(store.LookupConfirmed("あずきです").empty());
}

TEST(AutoWordStoreTest, IngestTrendingSkipsRejectedAndKeepsMiningSource) {
  AutoWordStore store(TempPath("azookey_auto_word_trending.tsv"),
                      &azookey::learning::test::Crypto());
  store.Observe("あずきー", "あずきー", kNow, 3, false);
  store.Observe("きゃくたい", "きゃくたい", kNow, 3, false);
  ASSERT_TRUE(store.Reject("きゃくたい", "きゃくたい"));

  std::vector<AutoWord> batch;
  AutoWord mined_collision;
  mined_collision.surface = "あずきー";
  mined_collision.reading = "あずきー";
  mined_collision.source = AutoWordSource::Trending;
  mined_collision.score = 0.9;
  batch.push_back(mined_collision);

  AutoWord rejected_collision;
  rejected_collision.surface = "きゃくたい";
  rejected_collision.reading = "きゃくたい";
  rejected_collision.source = AutoWordSource::Trending;
  batch.push_back(rejected_collision);

  AutoWord fresh;
  fresh.surface = "しんごたんご";
  fresh.reading = "しんごたんご";
  fresh.source = AutoWordSource::Trending;
  batch.push_back(fresh);

  AutoWord no_reading;
  no_reading.surface = "よみなし";
  batch.push_back(no_reading);

  store.IngestTrending(batch, kNow + 100, false);

  // Local observation wins the source on a collision.
  const auto pending = store.ListByState(AutoWordState::Pending);
  bool saw_mined = false;
  bool saw_fresh = false;
  for (const auto& word : pending) {
    if (word.surface == "あずきー") {
      EXPECT_EQ(word.source, AutoWordSource::Mining);
      saw_mined = true;
    }
    if (word.surface == "しんごたんご") {
      EXPECT_EQ(word.source, AutoWordSource::Trending);
      saw_fresh = true;
    }
  }
  EXPECT_TRUE(saw_mined);
  EXPECT_TRUE(saw_fresh);
  // The rejected word stays rejected, and the entry with no reading is dropped.
  EXPECT_EQ(store.ListByState(AutoWordState::Rejected).size(), 1u);
  EXPECT_EQ(store.Size(), 3u);
}

TEST(AutoWordStoreTest, PrunePendingDropsOnlyStalePendingWords) {
  AutoWordStore store(TempPath("azookey_auto_word_prune.tsv"), &azookey::learning::test::Crypto());
  store.Observe("ふるいご", "ふるいご", kNow - 100 * kDay, 3, false);
  store.Observe("あたらしいご", "あたらしいご", kNow, 3, false);
  store.Observe("かくていご", "かくていご", kNow - 100 * kDay, 3, false);
  ASSERT_TRUE(store.Confirm("かくていご", "かくていご"));
  store.Observe("きゃくたいご", "きゃくたいご", kNow - 100 * kDay, 3, false);
  ASSERT_TRUE(store.Reject("きゃくたいご", "きゃくたいご"));

  EXPECT_EQ(store.PrunePending(kNow, azookey::learning::kAutoWordDefaultPendingMaxAgeSec), 1u);
  // Confirmed and rejected words survive regardless of age.
  EXPECT_EQ(store.Size(), 3u);
  EXPECT_EQ(store.ListByState(AutoWordState::Pending).size(), 1u);
  EXPECT_EQ(store.ListByState(AutoWordState::Confirmed).size(), 1u);
  EXPECT_EQ(store.ListByState(AutoWordState::Rejected).size(), 1u);
}

TEST(AutoWordStoreTest, SaveLoadRoundTrip) {
  const auto path = TempPath("azookey_auto_word_roundtrip.tsv");
  {
    AutoWordStore store(path, &azookey::learning::test::Crypto());
    store.Observe("あずきー", "あずきー", kNow, 3, false);
    store.Observe("あずきー", "あずきー", kNow + 5, 3, false);
    store.Observe("かくていご", "かくていご", kNow, 3, false);
    ASSERT_TRUE(store.Confirm("かくていご", "かくていご"));
    store.Observe("きゃくたいご", "きゃくたいご", kNow, 3, false);
    ASSERT_TRUE(store.Reject("きゃくたいご", "きゃくたいご"));
    ASSERT_TRUE(store.Save());
  }

  AutoWordStore reloaded(path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.Size(), 3u);
  const auto pending = reloaded.ListByState(AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].surface, "あずきー");
  EXPECT_EQ(pending[0].count, 2u);
  EXPECT_EQ(pending[0].first_seen_epoch, kNow);
  EXPECT_EQ(pending[0].last_seen_epoch, kNow + 5);
  EXPECT_EQ(reloaded.LookupConfirmed("かくていご").size(), 1u);
  // A rejected word survives the round trip, so it stays blocked after restart.
  ASSERT_EQ(reloaded.ListByState(AutoWordState::Rejected).size(), 1u);
  EXPECT_FALSE(reloaded.Observe("きゃくたいご", "きゃくたいご", kNow, 1, true));

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST(AutoWordStoreTest, ScoreSurvivesSaveLoadExactly) {
  const auto path = TempPath("azookey_auto_word_score.tsv");
  // Neither value fits in six significant digits.
  const double first = 1.0 / 3.0;
  const double second = 0.1 + 0.2;
  {
    AutoWordStore store(path, &azookey::learning::test::Crypto());
    store.IngestTrending({AutoWord{"推し活", "おしかつ", AutoWordSource::Trending,
                                   AutoWordState::Pending, 1, 0, 0, first},
                          AutoWord{"界隈", "かいわい", AutoWordSource::Trending,
                                   AutoWordState::Pending, 1, 0, 0, second}},
                         kNow, false);
    ASSERT_TRUE(store.Save());
  }

  AutoWordStore reloaded(path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  for (const auto& word : reloaded.ListByState(AutoWordState::Pending)) {
    EXPECT_EQ(word.score, word.surface == "推し活" ? first : second) << word.surface;
  }
  EXPECT_EQ(reloaded.Size(), 2u);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST(AutoWordStoreTest, SetStateReportsThePreviousState) {
  AutoWordStore store(TempPath("azookey_auto_word_set_state.tsv"),
                      &azookey::learning::test::Crypto());
  EXPECT_FALSE(store.SetState("なし", "なし", AutoWordState::Confirmed));

  store.Observe("あずきー", "あずきー", kNow, 3, false);
  EXPECT_EQ(store.SetState("あずきー", "あずきー", AutoWordState::Confirmed),
            AutoWordState::Pending);
  EXPECT_EQ(store.SetState("あずきー", "あずきー", AutoWordState::Confirmed),
            AutoWordState::Confirmed);
  // Unlike Confirm/Reject it can go back to Pending, which is what a rollback needs.
  EXPECT_EQ(store.SetState("あずきー", "あずきー", AutoWordState::Pending),
            AutoWordState::Confirmed);
  EXPECT_TRUE(store.LookupConfirmed("あずきー").empty());

  // A rollback only lands on the state it expects to undo.
  EXPECT_FALSE(store.CompareAndSetState("あずきー", "あずきー", AutoWordState::Confirmed,
                                        AutoWordState::Rejected));
  EXPECT_TRUE(store.CompareAndSetState("あずきー", "あずきー", AutoWordState::Pending,
                                       AutoWordState::Rejected));
  EXPECT_EQ(store.ListByState(AutoWordState::Rejected).size(), 1u);
  EXPECT_FALSE(
      store.CompareAndSetState("なし", "なし", AutoWordState::Pending, AutoWordState::Confirmed));
}

TEST(AutoWordStoreTest, RoundTripsSurfacesContainingTabs) {
  const auto path = TempPath("azookey_auto_word_escape.tsv");
  const std::string surface = "あず\tきー";
  {
    AutoWordStore store(path, &azookey::learning::test::Crypto());
    store.Observe(surface, "あずきー", kNow, 3, false);
    ASSERT_TRUE(store.Save());
  }

  AutoWordStore reloaded(path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  const auto pending = reloaded.ListByState(AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].surface, surface);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST(AutoWordStoreTest, MissingFileLoadsAsEmptyStore) {
  AutoWordStore store(TempPath("azookey_auto_word_missing.tsv"),
                      &azookey::learning::test::Crypto());
  EXPECT_TRUE(store.Load());
  EXPECT_EQ(store.Size(), 0u);
}

TEST(AutoWordStoreTest, SkipsCorruptRowsAndKeepsTheRest) {
  const auto path = TempPath("azookey_auto_word_corrupt.tsv");
  WriteFile(path,
            "# azookey-auto-word-store v1\n"
            "# surface\treading\tsource\tstate\tcount\tfirst_seen_epoch\tlast_seen_epoch\tscore\n"
            "あずきー\tあずきー\tmining\tpending\t2\t1700000000\t1700000005\t0\n"
            "たりない\tたりない\tmining\tpending\t2\n"
            "へんなそーす\tへんなそーす\tunknown\tpending\t2\t1700000000\t1700000000\t0\n"
            "へんなすてーと\tへんなすてーと\tmining\tunknown\t2\t1700000000\t1700000000\t0\n"
            "かずでない\tかずでない\tmining\tpending\tx\t1700000000\t1700000000\t0\n"
            "\t\tmining\tpending\t1\t1700000000\t1700000000\t0\n"
            "かくてい\tかくてい\ttrending\tconfirmed\t7\t1700000000\t1700000100\t0.75\n");

  AutoWordStore store(path, &azookey::learning::test::Crypto());
  // A corrupt file is not a failed load: the readable rows are kept.
  EXPECT_TRUE(store.Load());
  EXPECT_EQ(store.Size(), 2u);
  const auto pending = store.ListByState(AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].surface, "あずきー");
  const auto confirmed = store.LookupConfirmed("かくてい");
  ASSERT_EQ(confirmed.size(), 1u);
  EXPECT_EQ(confirmed[0].source, AutoWordSource::Trending);
  EXPECT_EQ(confirmed[0].count, 7u);
  EXPECT_DOUBLE_EQ(confirmed[0].score, 0.75);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST(AutoWordStoreTest, ResetClearsTheTable) {
  AutoWordStore store(TempPath("azookey_auto_word_reset.tsv"), &azookey::learning::test::Crypto());
  store.Observe("あずきー", "あずきー", kNow, 3, false);
  ASSERT_EQ(store.Size(), 1u);

  store.Reset();
  EXPECT_EQ(store.Size(), 0u);
  EXPECT_EQ(store.ListByState(AutoWordState::Pending).size(), 0u);
}

TEST(AutoWordStoreTest, RoundTripsSurfacesThatStartWithAComment) {
  const auto path = TempPath("azookey_auto_word_hash.tsv");
  // Load() treats a leading '#' as a comment, so an unescaped one would drop the
  // whole record on the next read.
  const std::string surface = "#タグ";
  {
    AutoWordStore store(path, &azookey::learning::test::Crypto());
    store.Observe(surface, "たぐ", kNow, 3, false);
    ASSERT_TRUE(store.Save());
  }

  AutoWordStore reloaded(path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  const auto pending = reloaded.ListByState(AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].surface, surface);
  EXPECT_EQ(pending[0].reading, "たぐ");

  std::error_code ec;
  std::filesystem::remove(path, ec);
}
