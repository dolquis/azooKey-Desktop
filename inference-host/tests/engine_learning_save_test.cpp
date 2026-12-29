// Learning store saves that overlap with requests, deletions, imports and shutdown (DEV-2734,
// docs/learning-data-management-spec.md section 11.1).

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "../../learning/tests/TestByteCrypto.h"
#include "ScopedTempDirectory.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/logging/RuntimeLogger.h"

// Named, since a unity build puts this file beside engine_test.cpp, which has some of these names.
namespace engine_learning_save_test {
namespace {

using azookey::host::test::ScopedTempDirectory;

constexpr uint64_t kNowBase = 1'700'000'000ULL;

std::unique_ptr<azookey::host::InferenceEngine> MakeEngine(azookey::learning::LearningStore& store,
                                                           azookey::host::EngineConfig config) {
  return std::make_unique<azookey::host::InferenceEngine>(
      std::make_unique<azookey::core::SimpleConverter>(), &store, config);
}

// Holds the first `held` learning store saves of an engine before they write, until Release lets
// them go one by one. The `failing`th save, counted from 1, fails by an exception.
class LearningSaveGate {
 public:
  LearningSaveGate(azookey::host::InferenceEngine& engine, size_t held, size_t failing = 0)
      : held_(held), failing_(failing) {
    engine.SetBeforeLearningSaveForTests([this](std::chrono::milliseconds) { Enter(); });
  }
  // Whether `count` saves have started.
  bool WaitForSaves(size_t count) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(10), [&] { return entered_ >= count; });
  }
  void Release() {
    std::lock_guard lock(mutex_);
    ++released_;
    cv_.notify_all();
  }
  size_t saves() {
    std::lock_guard lock(mutex_);
    return entered_;
  }

 private:
  void Enter() {
    std::unique_lock lock(mutex_);
    const auto number = ++entered_;
    cv_.notify_all();
    // Bounded, so that a failed test ends.
    if (number <= held_)
      cv_.wait_for(lock, std::chrono::seconds(30), [&] { return released_ >= number; });
    if (number == failing_) throw std::runtime_error("synthetic learning save failure");
  }

  const size_t held_;
  const size_t failing_;
  std::mutex mutex_;
  std::condition_variable cv_;
  size_t entered_{0};
  size_t released_{0};
};

// Saves only at the start of a burst and every `every_n` observations.
azookey::host::EngineConfig LearningSaveConfig(size_t every_n) {
  azookey::host::EngineConfig config;
  config.auto_word_mining_enabled = false;
  config.learning_flush_every_n = every_n;
  config.learning_flush_interval_sec = 3600;
  return config;
}

bool SavedPair(const std::string& path, const std::string& reading, const std::string& surface) {
  azookey::learning::LearningStore saved(path, &azookey::learning::test::Crypto());
  return saved.LoadReadOnly() && saved.Rows(reading, surface) != nullptr;
}

constexpr auto kSaveReply = std::chrono::seconds(10);
constexpr auto kSaveStillWaits = std::chrono::milliseconds(100);

}  // namespace

// DEV-2734: what is observed while a save writes its copy stays unsaved, and a copy that was not
// written is unsaved again with it, down to the count that brings the next save.
TEST(EngineLearningSaveTest, ObservationsDuringASaveWaitForTheNextOne) {
  for (const bool fails : {false, true}) {
    SCOPED_TRACE(fails);
    ScopedTempDirectory temp;
    const auto path = temp.File("learning.tsv");
    azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
    auto engine = MakeEngine(store, LearningSaveConfig(3));
    LearningSaveGate gate(*engine, 1, fails ? 1 : 0);
    auto first = std::async(std::launch::async,
                            [&] { return engine->CommitObservation("いち", "一", kNowBase); });
    ASSERT_TRUE(gate.WaitForSaves(1));
    auto second = std::async(std::launch::async,
                             [&] { return engine->CommitObservation("に", "二", kNowBase + 1); });
    EXPECT_EQ(second.wait_for(kSaveReply), std::future_status::ready);
    EXPECT_EQ(first.wait_for(kSaveStillWaits), std::future_status::timeout);
    gate.Release();
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(second.get());

    EXPECT_TRUE(store.dirty());
    EXPECT_EQ(engine->last_error().has_value(), fails);
    EXPECT_EQ(SavedPair(path, "いち", "一"), !fails);
    EXPECT_FALSE(SavedPair(path, "に", "二"));
    // Unsaved are two after the failure and one after the save, and three bring the next.
    ASSERT_TRUE(engine->CommitObservation("さん", "三", kNowBase + 2));
    EXPECT_EQ(gate.saves(), fails ? 2u : 1u);
    EXPECT_EQ(store.dirty(), !fails);
    EXPECT_TRUE(engine->FlushLearningStore());
    EXPECT_FALSE(store.dirty());
    for (const auto& [reading, surface] :
         {std::pair{"いち", "一"}, std::pair{"に", "二"}, std::pair{"さん", "三"}})
      EXPECT_TRUE(SavedPair(path, reading, surface)) << reading;
  }
}

// Saves never overlap, so an older copy cannot replace a newer one: a save that comes due during
// another is left to the flush worker, and an explicit one waits.
TEST(EngineLearningSaveTest, ASaveDuringAnotherComesAfterIt) {
  enum class Next { Worker, Flush, ModelLoad };
  for (const auto next : {Next::Worker, Next::Flush, Next::ModelLoad}) {
    SCOPED_TRACE(static_cast<int>(next));
    ScopedTempDirectory temp;
    const auto path = temp.File("learning.tsv");
    azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
    auto engine = MakeEngine(store, LearningSaveConfig(next == Next::Worker ? 1 : 1000));
    LearningSaveGate gate(*engine, 1);
    auto first = std::async(std::launch::async,
                            [&] { return engine->CommitObservation("いち", "一", kNowBase); });
    ASSERT_TRUE(gate.WaitForSaves(1));
    auto second = std::async(std::launch::async,
                             [&] { return engine->CommitObservation("に", "二", kNowBase + 1); });
    EXPECT_EQ(second.wait_for(kSaveReply), std::future_status::ready);
    std::future<bool> explicit_save;
    if (next != Next::Worker) {
      explicit_save = std::async(std::launch::async, [&] {
        return next == Next::Flush ? engine->FlushLearningStore()
                                   : engine->LoadModelWithResult().ok;
      });
      EXPECT_EQ(explicit_save.wait_for(kSaveStillWaits), std::future_status::timeout);
    }
    EXPECT_EQ(gate.saves(), 1u);
    gate.Release();
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(second.get());
    EXPECT_TRUE(gate.WaitForSaves(2));
    if (explicit_save.valid()) EXPECT_TRUE(explicit_save.get());
    // Waits for the worker's save, and finds nothing left to write.
    EXPECT_TRUE(engine->FlushLearningStore());
    EXPECT_EQ(gate.saves(), 2u);
    EXPECT_TRUE(SavedPair(path, "いち", "一"));
    EXPECT_TRUE(SavedPair(path, "に", "二"));
  }
}

// What a user deletes or imports during a save is not undone by the copy being written.
TEST(EngineLearningSaveTest, ErasureAndImportWaitForARunningSave) {
  using azookey::host::InferenceEngine;
  using azookey::host::LearningDataStore;
  enum class Operation { ForgetPair, ForgetEntry, Reset, Import };
  for (const auto operation :
       {Operation::ForgetPair, Operation::ForgetEntry, Operation::Reset, Operation::Import}) {
    for (const bool fails : {false, true}) {
      SCOPED_TRACE(static_cast<int>(operation));
      SCOPED_TRACE(fails);
      ScopedTempDirectory temp;
      const auto archive = std::filesystem::path(temp.File("backup.zip"));
      {
        azookey::learning::LearningStore source(temp.File("source.tsv"),
                                                &azookey::learning::test::Crypto());
        source.Observe("そと", "外", 1.0, kNowBase);
        auto exporter = MakeEngine(source, LearningSaveConfig(1000));
        exporter->SetBackupCrypto(&azookey::learning::test::Crypto());
        ASSERT_EQ(
            exporter->ExportLearningData({LearningDataStore::Learning}, archive, true, {}).error,
            azookey::host::BackupError::None);
      }
      const auto path = temp.File("learning.tsv");
      azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
      auto engine = MakeEngine(store, LearningSaveConfig(1000));
      engine->SetBackupCrypto(&azookey::learning::test::Crypto());
      LearningSaveGate gate(*engine, 1, fails ? 1 : 0);
      auto commit = std::async(std::launch::async,
                               [&] { return engine->CommitObservation("いち", "一", kNowBase); });
      ASSERT_TRUE(gate.WaitForSaves(1));
      const auto page = engine->ListLearningEntries(LearningDataStore::Learning, "一", 0, 10);
      auto change = std::async(std::launch::async, [&] {
        switch (operation) {
          case Operation::ForgetPair:
            return engine->ForgetLearningPair("いち", "一") ==
                   InferenceEngine::ForgetOutcome::Forgotten;
          case Operation::ForgetEntry:
            return !page.entries.empty() && engine->ForgetLearningEntry(LearningDataStore::Learning,
                                                                        page.entries.front().id) ==
                                                InferenceEngine::ForgetOutcome::Forgotten;
          case Operation::Reset:
            return engine->ResetLearningStore(LearningDataStore::Learning) ==
                   InferenceEngine::ResetOutcome::Reset;
          case Operation::Import:
            break;
        }
        return engine
                   ->ImportLearningData({LearningDataStore::Learning}, archive,
                                        azookey::learning::ImportConflictPolicy::Merge)
                   .error == azookey::host::BackupError::None;
      });
      EXPECT_EQ(change.wait_for(kSaveStillWaits), std::future_status::timeout);
      gate.Release();
      EXPECT_TRUE(commit.get());
      EXPECT_TRUE(change.get());

      const bool imports = operation == Operation::Import;
      EXPECT_FALSE(store.dirty());
      EXPECT_EQ(SavedPair(path, "いち", "一"), imports);
      EXPECT_EQ(SavedPair(path, "そと", "外"), imports);
      // Nothing is left that a later save would bring back.
      EXPECT_TRUE(engine->FlushLearningStore());
      EXPECT_EQ(SavedPair(path, "いち", "一"), imports);
    }
  }
}

// Section 4.5: an import whose learning store was not saved answers io and keeps the merge, and a
// commit that came during that save keeps its place beside it.
TEST(EngineLearningSaveTest, AFailedImportSaveKeepsTheMergeAndTheCommitDuringIt) {
  using azookey::host::LearningDataStore;
  ScopedTempDirectory temp;
  const auto archive = std::filesystem::path(temp.File("backup.zip"));
  const auto path = temp.File("learning.tsv");
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  store.Observe("そと", "外", 1.0, kNowBase);
  auto engine = MakeEngine(store, LearningSaveConfig(1000));
  engine->SetBackupCrypto(&azookey::learning::test::Crypto());
  ASSERT_EQ(engine->ExportLearningData({LearningDataStore::Learning}, archive, true, {}).error,
            azookey::host::BackupError::None);
  ASSERT_EQ(engine->ResetLearningStore(LearningDataStore::Learning),
            azookey::host::InferenceEngine::ResetOutcome::Reset);

  LearningSaveGate gate(*engine, 1, 1);
  auto imported = std::async(std::launch::async, [&] {
    return engine->ImportLearningData({LearningDataStore::Learning}, archive,
                                      azookey::learning::ImportConflictPolicy::Merge);
  });
  ASSERT_TRUE(gate.WaitForSaves(1));
  auto commit = std::async(std::launch::async,
                           [&] { return engine->CommitObservation("いち", "一", kNowBase + 1); });
  EXPECT_EQ(commit.wait_for(kSaveReply), std::future_status::ready);
  gate.Release();
  EXPECT_EQ(imported.get().error, azookey::host::BackupError::Io);
  EXPECT_TRUE(commit.get());
  EXPECT_TRUE(store.dirty());
  EXPECT_FALSE(SavedPair(path, "そと", "外"));
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_TRUE(SavedPair(path, "そと", "外"));
  EXPECT_TRUE(SavedPair(path, "いち", "一"));
}

// A caller that holds a started save may take learning_history_mutex_ again before it writes, as
// the Dispatcher does for the English a commit turned down. An erasure that waits for that save
// must leave the mutex free.
TEST(EngineLearningSaveTest, ACommitGetsPastAnErasureThatWaitsForItsSave) {
  using azookey::host::InferenceEngine;
  using azookey::host::LearningDataStore;
  enum class Operation { ForgetPair, ForgetEntry, Reset, Import, Flush };
  for (const auto operation : {Operation::ForgetPair, Operation::ForgetEntry, Operation::Reset,
                               Operation::Import, Operation::Flush}) {
    SCOPED_TRACE(static_cast<int>(operation));
    ScopedTempDirectory temp;
    const auto path = temp.File("learning.tsv");
    azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
    auto engine = MakeEngine(store, LearningSaveConfig(1000));
    std::optional<InferenceEngine::PendingLearningSave> save(std::in_place);
    ASSERT_TRUE(engine->CommitObservation("いち", "一", kNowBase, {}, {}, {}, nullptr, nullptr, {},
                                          nullptr, nullptr, true, &*save));
    EXPECT_FALSE(std::filesystem::exists(
        azookey::learning::EncryptedPathFor(azookey::learning::LearningStoreV2PathFor(path))))
        << "left to the caller";
    auto waiting = std::async(std::launch::async, [&] {
      switch (operation) {
        case Operation::ForgetPair:
          (void)engine->ForgetLearningPair("いち", "一");
          break;
        case Operation::ForgetEntry:
          (void)engine->ForgetLearningEntry(LearningDataStore::Learning, "");
          break;
        case Operation::Reset:
          (void)engine->ResetLearningStore(LearningDataStore::Learning);
          break;
        case Operation::Import:
          (void)engine->ImportLearningData({LearningDataStore::Learning}, temp.File("none.zip"),
                                           azookey::learning::ImportConflictPolicy::Merge);
          break;
        case Operation::Flush:
          (void)engine->FlushLearningStore();
          break;
      }
    });
    EXPECT_EQ(waiting.wait_for(kSaveStillWaits), std::future_status::timeout);
    auto history = std::async(std::launch::async,
                              [&] { return engine->CommitObservation("に", "二", kNowBase + 1); });
    EXPECT_EQ(history.wait_for(kSaveReply), std::future_status::ready);
    save.reset();
    waiting.get();
    EXPECT_TRUE(history.get());
  }
}

// A save that ends by an exception counts as failed and leaves nothing that would block the next
// one, also when the engine is being destroyed: the observations are on disk afterwards.
TEST(EngineLearningSaveTest, ShutdownDuringAFailingSaveStillSavesEverything) {
  ScopedTempDirectory temp;
  const auto path = temp.File("learning.tsv");
  const auto log_path = temp.File("host.log");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  auto engine = std::make_unique<azookey::host::InferenceEngine>(
      std::make_unique<azookey::core::SimpleConverter>(), &store, LearningSaveConfig(1), &logger);
  engine->SetStalledLearningSaveThresholdForTests(std::chrono::milliseconds(0));
  LearningSaveGate gate(*engine, 2, 2);
  auto first = std::async(std::launch::async,
                          [&] { return engine->CommitObservation("いち", "一", kNowBase); });
  ASSERT_TRUE(gate.WaitForSaves(1));
  auto second = std::async(std::launch::async,
                           [&] { return engine->CommitObservation("に", "二", kNowBase + 1); });
  EXPECT_EQ(second.wait_for(kSaveReply), std::future_status::ready);
  gate.Release();
  EXPECT_TRUE(first.get());
  EXPECT_TRUE(second.get());
  // The second save is the flush worker's.
  ASSERT_TRUE(gate.WaitForSaves(2));
  auto shutdown = std::async(std::launch::async, [&] { engine.reset(); });
  EXPECT_EQ(shutdown.wait_for(kSaveStillWaits), std::future_status::timeout);
  gate.Release();
  shutdown.get();
  EXPECT_EQ(gate.saves(), 3u);
  EXPECT_FALSE(store.dirty());
  EXPECT_TRUE(SavedPair(path, "いち", "一"));
  EXPECT_TRUE(SavedPair(path, "に", "二"));
}

// The same while the engine lives on: the save that threw is not seen as running any more.
TEST(EngineLearningSaveTest, ASaveThatThrowsIsOver) {
  ScopedTempDirectory temp;
  const auto path = temp.File("learning.tsv");
  const auto log_path = temp.File("host.log");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store,
                                        LearningSaveConfig(1000), &logger);
  engine.SetStalledLearningSaveThresholdForTests(std::chrono::milliseconds(0));
  LearningSaveGate gate(engine, 0, 1);
  EXPECT_TRUE(engine.CommitObservation("いち", "一", kNowBase));
  EXPECT_TRUE(store.dirty());
  EXPECT_TRUE(engine.last_error().has_value());
  engine.LogStalledLearningSave();
  std::ifstream log(log_path);
  const std::string text((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
  EXPECT_EQ(text.find("learning_save_stalled"), std::string::npos) << text;

  auto flush = std::async(std::launch::async, [&] { return engine.FlushLearningStore(); });
  ASSERT_EQ(flush.wait_for(kSaveReply), std::future_status::ready);
  EXPECT_TRUE(flush.get());
  EXPECT_TRUE(SavedPair(path, "いち", "一"));
}

}  // namespace engine_learning_save_test
