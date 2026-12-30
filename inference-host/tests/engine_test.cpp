#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../../learning/tests/HeldSaveCrypto.h"
#include "../../learning/tests/TestByteCrypto.h"
#include "../../reranker/tests/MockTinyRerankerRuntime.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/SettingsStore.h"
#include "azookey/host/TypoCorrectionPolicy.h"
#include "azookey/host/ZenzaiModelConverter.h"
#include "azookey/ipc/Limits.h"
#include "azookey/learning/AtomicFile.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/ContextHash.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/FileLock.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/TypoPattern.h"
#include "azookey/learning/UserDictionary.h"

namespace {

using azookey::learning::EncryptedPathFor;

constexpr uint64_t kNowBase = 1'700'000'000ULL;

std::unique_ptr<azookey::host::InferenceEngine> MakeEngine(azookey::learning::LearningStore& store,
                                                           azookey::host::EngineConfig cfg) {
  return std::make_unique<azookey::host::InferenceEngine>(
      std::make_unique<azookey::core::SimpleConverter>(), &store, cfg);
}

std::unique_ptr<azookey::host::InferenceEngine> MakeEngine(
    azookey::learning::LearningStore& store) {
  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  return MakeEngine(store, cfg);
}

std::string TempPath(const char* name) {
  return (std::filesystem::temp_directory_path() / name).string();
}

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
      path_ = base / ("azookey_engine_fixture_" + std::to_string(process_id) + "_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      "_" + std::to_string(next_id_++));
      if (std::filesystem::create_directory(path_)) return;
    }
    throw std::runtime_error("Could not create a unique engine test directory");
  }

  ~ScopedTempDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  ScopedTempDirectory(const ScopedTempDirectory&) = delete;
  ScopedTempDirectory& operator=(const ScopedTempDirectory&) = delete;

  std::string File(const char* name) const { return (path_ / name).string(); }

 private:
  std::filesystem::path path_;
  static inline std::atomic<uint64_t> next_id_{0};
};

// Where a LearningStore constructed with `path` saves (the v2 file, .enc).
std::filesystem::path StoredLearningPath(const std::filesystem::path& path) {
  return EncryptedPathFor(azookey::learning::LearningStoreV2PathFor(path));
}

// The constructor still accepts the legacy path, while persistence uses .enc
// (and, for the learning store, the v2 file beside it). Return the removal
// status of the saved file for tests that assert a prior flush.
int RemoveProtectedStoreFile(const std::filesystem::path& path) {
  std::error_code ec;
  bool removed = false;
  for (const auto& base : {path, azookey::learning::LearningStoreV2PathFor(path)}) {
    removed = std::filesystem::remove(EncryptedPathFor(base), ec) || removed;
    std::filesystem::remove(base, ec);
    auto backup = base;
    backup += ".bak";
    std::filesystem::remove(backup, ec);
  }
  return removed ? 0 : -1;
}

bool WaitForFileExists(const std::filesystem::path& target, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (std::filesystem::exists(target)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return std::filesystem::exists(target);
}
void WriteMinimalGguf(const std::filesystem::path& path, uint32_t version = 3) {
  std::ofstream out(path, std::ios::binary);
  out.write("GGUF", 4);
  const unsigned char bytes[4] = {
      static_cast<unsigned char>(version & 0xFF),
      static_cast<unsigned char>((version >> 8) & 0xFF),
      static_cast<unsigned char>((version >> 16) & 0xFF),
      static_cast<unsigned char>((version >> 24) & 0xFF),
  };
  out.write(reinterpret_cast<const char*>(bytes), 4);
}

void EnableMockZenzaiCandidatesForTests(azookey::host::ModelLoadOptions& options) {
  options.mock_zenzai_candidates_for_tests = true;
}

bool ProbeOnlyGgufUnsupportedWithRealLlama() {
#if AZOOKEY_WITH_LLAMA_CPP
  return true;
#else
  return false;
#endif
}

size_t CountOccurrences(const std::string& haystack, const std::string& needle) {
  size_t count = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

class ThrowOnceConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string& kana,
                                                const azookey::core::ConversionContext&) override {
    if (!threw_) {
      threw_ = true;
      throw std::runtime_error("first fallback attempt failed");
    }
    return {{kana, kana, 1.0, azookey::core::CandidateSource::Heuristic, "fallback"}};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string&, const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

 private:
  bool threw_{false};
};

class BlockingConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string& kana,
                                                const azookey::core::ConversionContext&) override {
    WaitForRelease();
    return {azookey::core::Candidate{kana, kana, 1.0, azookey::core::CandidateSource::Heuristic,
                                     "blocking-converter"}};
  }

  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

  bool WaitUntilEntered(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this]() { return entered_; });
  }

  void Release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }

 private:
  void WaitForRelease() {
    std::unique_lock<std::mutex> lock(mutex_);
    entered_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this]() { return released_; });
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  bool entered_{false};
  bool released_{false};
};

// One-shot, bounded disk-I/O barrier. A released barrier also lets a delayed
// worker finish when an assertion detects it never reached Encrypt in time.
class BlockingLearningSaveCrypto final : public azookey::learning::ByteCrypto {
 public:
  void Arm(bool fail) {
    fail_ = fail;
    armed_ = true;
  }
  bool WaitUntilEntered(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] { return entered_; });
  }
  void Release() {
    {
      std::lock_guard lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }
  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    if (armed_.exchange(false)) {
      std::unique_lock lock(mutex_);
      entered_ = true;
      cv_.notify_all();
      if (!cv_.wait_for(lock, std::chrono::seconds(30), [&] { return released_; }) || fail_) {
        return false;
      }
    }
    return cipher_.Encrypt(plain, cipher);
  }
  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    return cipher_.Decrypt(cipher, plain);
  }

 private:
  azookey::learning::test::TestByteCrypto cipher_;
  mutable std::atomic<bool> armed_{false};
  bool fail_{false};
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  mutable bool entered_{false};
  bool released_{false};
};

class DeadlineCapturingConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    saw_deadline_ = context.deadline.has_value();
    if (context.deadline) {
      remaining_budget_ = std::chrono::duration_cast<std::chrono::milliseconds>(
          *context.deadline - std::chrono::steady_clock::now());
    }
    return {azookey::core::Candidate{kana, kana, 1.0, azookey::core::CandidateSource::Model,
                                     "deadline-best-so-far"}};
  }

  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

  bool saw_deadline() const { return saw_deadline_; }
  std::chrono::milliseconds remaining_budget() const { return remaining_budget_; }

 private:
  bool saw_deadline_{false};
  std::chrono::milliseconds remaining_budget_{};
};

class ContextCapturingConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    last_context = context;
    return {{"候補1", kana, 4.0, azookey::core::CandidateSource::Model, "capture-1"},
            {"候補2", kana, 3.0, azookey::core::CandidateSource::Model, "capture-2"},
            {"候補3", kana, 2.0, azookey::core::CandidateSource::Model, "capture-3"}};
  }

  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

  azookey::core::ConversionContext last_context;
};

class PredictionConverter final : public azookey::core::IConverter {
 public:
  explicit PredictionConverter(std::vector<azookey::core::Candidate> predictions)
      : predictions_(std::move(predictions)) {}

  std::vector<azookey::core::Candidate> Convert(const std::string&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }

  std::vector<azookey::core::Candidate> PredictNext(
      const std::string&, const azookey::core::ConversionContext&) override {
    return predictions_;
  }

  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }

  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

 private:
  std::vector<azookey::core::Candidate> predictions_;
};

class ThrowingLearningStore final : public azookey::learning::LearningStore {
 public:
  ThrowingLearningStore()
      : azookey::learning::LearningStore(TempPath("azookey_host_engine_reranker_throw.tsv"),
                                         &azookey::learning::test::Crypto()) {}

  double Score(const std::string&, const std::string&, uint64_t) const override {
    throw std::runtime_error("candidate text private-score-failure");
  }
};

class CancelOnScoreLearningStore final : public azookey::learning::LearningStore {
 public:
  explicit CancelOnScoreLearningStore(std::atomic<bool>& cancel)
      : azookey::learning::LearningStore(TempPath("azookey_host_rerank_cancel.tsv"),
                                         &azookey::learning::test::Crypto()),
        cancel_(cancel) {}

  double Score(const std::string&, const std::string&, uint64_t) const override {
    cancel_.store(true, std::memory_order_relaxed);
    return 0.0;
  }

 private:
  std::atomic<bool>& cancel_;
};
}  // namespace

TEST(InferenceEngineTest, LocalAiCleanupRealModelSmoke) {
#ifndef AZOOKEY_AI_TEST_MODEL
  GTEST_SKIP() << "Requires llama.cpp and an explicit AZOOKEY_ZENZAI_TEST_MODEL";
#else
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                        {});
  azookey::host::ModelLoadOptions model;
  model.path = AZOOKEY_AI_TEST_MODEL;
  ASSERT_TRUE(engine.LoadModel(model));
  azookey::host::AiTransformRequest request;
  request.task = azookey::host::AiTask::Cleanup;
  request.ai_allowed = true;
  request.text = "きょうはいいてんきです";
  request.raw_romaji = "kyouhaiitenkidesu";
  azookey::host::AiBackendOptions options;
  options.backend = "local-zenzai";
  const auto result = azookey::host::AiBackend().Transform(
      request, options, nullptr, [&](const auto& input, const auto* cancel, auto deadline) {
        return engine.TransformLocal(input, cancel, deadline);
      });
  ASSERT_TRUE(result.ok) << static_cast<int>(result.error_class);
  EXPECT_FALSE(result.result.empty());
  EXPECT_EQ(result.result.find("。"), std::string::npos);
  RecordProperty("cleanup_result", result.result);
#endif
}

TEST(InferenceEngineTest, QueryWithLearningBoost) {
  const char* path = "azookey_host_engine_learning.tsv";
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  auto engine = MakeEngine(store);

  // First conversion - 日本 is the static top.
  auto first = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(first.empty());
  EXPECT_EQ(first.front().surface, "日本");

  // Commit 二本 three times to outweigh the static gap.
  engine->CommitObservation("にほん", "二本", kNowBase + 1);
  engine->CommitObservation("にほん", "二本", kNowBase + 2);
  engine->CommitObservation("にほん", "二本", kNowBase + 3);

  auto fourth = engine->QueryCandidates("にほん", "", kNowBase + 4);
  ASSERT_FALSE(fourth.empty());
  EXPECT_EQ(fourth.front().surface, "二本");

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, QueryAppliesConfiguredCandidateAndUnicodeContextLimits) {
  auto converter = std::make_unique<ContextCapturingConverter>();
  auto* capture = converter.get();
  azookey::host::EngineConfig config;
  config.max_candidates = 2;
  config.max_context_length = 3;
  azookey::host::InferenceEngine engine(std::move(converter), nullptr, config);

  const auto candidates = engine.QueryCandidates("かな", "prefix日本語", kNowBase);

  EXPECT_EQ(capture->last_context.preceding_text, "日本語");
  EXPECT_EQ(capture->last_context.max_candidates, 2u);
  ASSERT_EQ(candidates.size(), 2u);
  EXPECT_EQ(candidates[0].surface, "候補1");
  EXPECT_EQ(candidates[1].surface, "候補2");
}

TEST(InferenceEngineTest, RequestCandidateLimitCannotExceedConfiguredLimit) {
  auto converter = std::make_unique<ContextCapturingConverter>();
  auto* capture = converter.get();
  azookey::host::EngineConfig config;
  config.max_candidates = 2;
  azookey::host::InferenceEngine engine(std::move(converter), nullptr, config);

  const auto candidates = engine.QueryCandidates("かな", "", kNowBase, nullptr, 10);

  EXPECT_EQ(capture->last_context.max_candidates, 2u);
  EXPECT_EQ(candidates.size(), 2u);
}

TEST(InferenceEngineTest, ConfiguredCandidateLimitCanExceedLegacyTipLimit) {
  auto converter = std::make_unique<ContextCapturingConverter>();
  auto* capture = converter.get();
  azookey::host::EngineConfig config;
  config.max_candidates = 12;
  azookey::host::InferenceEngine engine(std::move(converter), nullptr, config);

  (void)engine.QueryCandidates("かな", "", kNowBase, nullptr, 20);

  EXPECT_EQ(capture->last_context.max_candidates, 12u);
}

// DEV-1599: the Fast lane narrows only the Zenzai beam; without a model the fallback converter
// keeps its candidate limit.
TEST(InferenceEngineTest, FastLaneKeepsTheFallbackConverterCandidateLimit) {
  auto converter = std::make_unique<ContextCapturingConverter>();
  auto* capture = converter.get();
  azookey::host::EngineConfig config;
  config.max_candidates = 2;
  config.inference_lane = azookey::host::InferenceLane::Fast;
  azookey::host::InferenceEngine engine(std::move(converter), nullptr, config);

  const auto candidates = engine.QueryCandidates("かな", "", kNowBase);

  EXPECT_EQ(capture->last_context.max_candidates, 2u);
  EXPECT_FALSE(capture->last_context.live);
  EXPECT_EQ(candidates.size(), 2u);
}

TEST(InferenceEngineTest, CommitObservationDebouncesUntilCountThreshold) {
  const std::string path = TempPath("azookey_host_engine_learning_debounce_count.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 3;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("reading", "surface", kNowBase + 1);
  ASSERT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  ASSERT_EQ(RemoveProtectedStoreFile(path), 0);
  engine->CommitObservation("reading", "surface", kNowBase + 2);
  engine->CommitObservation("reading", "surface", kNowBase + 3);
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_TRUE(store.dirty());

  engine->CommitObservation("reading", "surface", kNowBase + 4);
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_FALSE(store.dirty());

  engine.reset();
  RemoveProtectedStoreFile(path);
}

// DEV-554: a CommitObservation resent after a pipe drop carries the same
// observation_id, so the Host must apply it exactly once.
TEST(InferenceEngineTest, CommitObservationIgnoresRepeatedObservationId) {
  const std::string path = TempPath("azookey_host_engine_observation_id_dedupe.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  EXPECT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:1"));
  const double after_first = store.Score("にほん", "二本", kNowBase + 1);

  EXPECT_FALSE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:1"));
  EXPECT_DOUBLE_EQ(store.Score("にほん", "二本", kNowBase + 1), after_first);

  // A different id is a different commit and must still be counted.
  EXPECT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:2"));
  EXPECT_GT(store.Score("にほん", "二本", kNowBase + 1), after_first);

  engine.reset();
  RemoveProtectedStoreFile(path);
}

// A TIP that predates DEV-554 sends no observation_id. Those observations carry
// no dedupe information, so every one of them must still be applied.
TEST(InferenceEngineTest, CommitObservationWithoutObservationIdIsNeverDeduped) {
  const std::string path = TempPath("azookey_host_engine_observation_id_absent.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  EXPECT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, ""));
  const double after_first = store.Score("にほん", "二本", kNowBase + 1);
  EXPECT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, ""));
  EXPECT_GT(store.Score("にほん", "二本", kNowBase + 1), after_first);

  engine.reset();
  RemoveProtectedStoreFile(path);
}

// The dedupe ring is bounded, so an id evicted by newer traffic is applied
// again. The bound is what keeps a long-lived Host from growing without limit.
TEST(InferenceEngineTest, CommitObservationDedupeRingEvictsOldestIds) {
  const std::string path = TempPath("azookey_host_engine_observation_id_evict.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100000;
  cfg.learning_flush_interval_sec = 100000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  ASSERT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:1"));
  // The ring covers every connected TIP's resend backlog at once; that many
  // distinct ids push "tip-a:1" out of it.
  const size_t ring_depth = static_cast<size_t>(azookey::ipc::kMaxPipeInstances) *
                            azookey::ipc::kMaxQueuedCommitObservations;
  for (size_t i = 0; i < ring_depth; ++i) {
    ASSERT_TRUE(engine->CommitObservation("かな", "仮名", kNowBase + 1,
                                          "tip-a:evict-" + std::to_string(i)));
  }
  EXPECT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:1"));

  engine.reset();
  RemoveProtectedStoreFile(path);
}

// DEV-554: one engine serves every connection, so a second TIP replaying its own
// backlog after a Host restart must not evict the first TIP's applied ids before
// that TIP gets to resend them.
TEST(InferenceEngineTest, CommitObservationDedupeSurvivesAnotherTipsFullBacklog) {
  const std::string path = TempPath("azookey_host_engine_observation_id_multi_tip.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100000;
  cfg.learning_flush_interval_sec = 100000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  ASSERT_TRUE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:1"));

  // Every other TIP the transport admits replays a full backlog.
  for (uint32_t tip = 1; tip < azookey::ipc::kMaxPipeInstances; ++tip) {
    for (size_t i = 0; i < azookey::ipc::kMaxQueuedCommitObservations; ++i) {
      ASSERT_TRUE(engine->CommitObservation(
          "かな", "仮名", kNowBase + 1, "tip-" + std::to_string(tip) + ":" + std::to_string(i)));
    }
  }

  // tip-a:1 is still covered, so its own resend is discarded as a duplicate.
  EXPECT_FALSE(engine->CommitObservation("にほん", "二本", kNowBase + 1, "tip-a:1"));

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, CommitObservationFlushesAfterInterval) {
  const std::string path = TempPath("azookey_host_engine_learning_debounce_interval.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 5;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("initial", "saved", kNowBase + 1);
  ASSERT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  ASSERT_EQ(RemoveProtectedStoreFile(path), 0);
  engine->CommitObservation("reading", "surface", kNowBase + 10);
  engine->CommitObservation("reading", "surface", kNowBase + 14);
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(path)));

  engine->CommitObservation("reading", "surface", kNowBase + 15);
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_FALSE(store.dirty());

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, CommitObservationFlushesAfterIntervalWithoutAnotherObservation) {
  const std::string path = TempPath("azookey_host_engine_learning_idle_interval.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("initial", "saved", kNowBase + 1);
  ASSERT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  ASSERT_EQ(RemoveProtectedStoreFile(path), 0);
  engine->CommitObservation("reading", "surface", kNowBase + 10);
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_TRUE(WaitForFileExists(StoredLearningPath(path), std::chrono::milliseconds(2500)));

  // The flush renames a complete temp file into place, so a failed Load here
  // is an open that lost to another handle on the fresh file (the rename
  // itself, or a scanner on CI runners). Retry the open instead of reading once.
  azookey::learning::LearningStore loaded(path, &azookey::learning::test::Crypto());
  const auto load_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
  bool load_ok = loaded.Load();
  while (!load_ok && std::chrono::steady_clock::now() < load_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    load_ok = loaded.Load();
  }
  ASSERT_TRUE(load_ok);
  EXPECT_GT(loaded.Score("reading", "surface", kNowBase + 10), 0.0);

  engine.reset();
  RemoveProtectedStoreFile(path);
}

// learning-data-management-spec section 11.1: a Host that does not serve yet saves neither channel,
// though both stores have unsaved rows, as after a load of the M7 files.
TEST(InferenceEngineTest, HeldLearningSavesWaitForTheRelease) {
  ScopedTempDirectory temp;
  const auto kana_path = temp.File("learning.tsv");
  const auto english_path = temp.File("english_learning.tsv");
  azookey::learning::LearningStore kana(kana_path, &azookey::learning::test::Crypto());
  azookey::learning::LearningStore english(english_path, &azookey::learning::test::Crypto());
  kana.Observe("m7", "kana", 0.8, kNowBase);
  english.Observe("m7", "english", 0.8, kNowBase);
  const azookey::learning::test::HeldSaveCrypto words_crypto;
  azookey::learning::AutoWordStore words(temp.File("auto_words.tsv"), &words_crypto);
  words.Observe("新語", "しんご", kNowBase, 3, false);

  azookey::host::EngineConfig cfg;
  // When the flush worker tries a failed save again. The rows above are no observations of the
  // engine, so it never saves them on its own.
  cfg.learning_flush_interval_sec = 1;
  const auto start = [&] {
    auto engine = MakeEngine(kana, cfg);
    engine->SetEnglishLearningStore(&english);
    engine->SetAutoWordStore(&words);
    engine->HoldLearningSaves();
    return engine;
  };

  auto engine = start();
  (void)engine->FlushLearningStore();
  engine.reset();
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(kana_path)));
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(english_path)));
  EXPECT_TRUE(kana.dirty());
  EXPECT_TRUE(english.dirty());
  EXPECT_TRUE(words.dirty());
  EXPECT_EQ(words_crypto.saves(), 0u);

  // The save that came due while they were held follows the release.
  engine = start();
  (void)engine->FlushLearningStore();
  engine->ReleaseLearningSaves();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!std::filesystem::exists(StoredLearningPath(kana_path)) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(kana_path)));
  engine.reset();
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(english_path)));
  EXPECT_FALSE(words.dirty());
}

TEST(InferenceEngineTest, FlushLearningStorePersistsPendingObservation) {
  const std::string path = TempPath("azookey_host_engine_learning_flush.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("reading", "surface", kNowBase + 1);
  ASSERT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  ASSERT_EQ(RemoveProtectedStoreFile(path), 0);
  engine->CommitObservation("pending", "observation", kNowBase + 2);
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_FALSE(store.dirty());

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, PrunesLearningStoreOnlyAtFlushBoundary) {
  const std::string path = TempPath("azookey_host_engine_learning_prune_on_flush.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_max_records = 1;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("a", "first", kNowBase + 1);
  ASSERT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  ASSERT_EQ(RemoveProtectedStoreFile(path), 0);
  engine->CommitObservation("b", "second", kNowBase + 2);
  engine->CommitObservation("b", "second", kNowBase + 3);
  EXPECT_EQ(store.size(), 2u);
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(path)));

  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_EQ(store.size(), 1u);
  EXPECT_EQ(store.Score("a", "first", kNowBase + 3), 0.0);
  EXPECT_GT(store.Score("b", "second", kNowBase + 3), 0.0);
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(path)));

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, SaveFailureKeepsDirtyStateAndCanRetry) {
  const auto root =
      std::filesystem::temp_directory_path() / "azookey_host_engine_learning_save_failure";
  const auto blocked_path = root / "learning-as-directory.tsv";
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(azookey::learning::LearningStoreV2PathFor(blocked_path));
  azookey::learning::LearningStore store(blocked_path.string(), &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 1;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("reading", "surface", kNowBase + 1);
  EXPECT_TRUE(store.dirty());
  ASSERT_TRUE(engine->last_error().has_value());
  EXPECT_NE(engine->last_error()->find("failed to save learning store"), std::string::npos);

  std::filesystem::remove_all(root);
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_FALSE(store.dirty());
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(blocked_path)));

  engine.reset();
  std::filesystem::remove_all(root);
}

#ifdef _WIN32
TEST(InferenceEngineTest, ShutdownFlushRecoversAfterTemporaryReplaceBlocker) {
  ScopedTempDirectory directory;
  const auto path = directory.File("learning.tsv");
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  azookey::host::EngineConfig cfg;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);
  engine->CommitObservation("first", "saved", kNowBase + 1);
  engine->CommitObservation("pending", "observation", kNowBase + 2);
  ASSERT_TRUE(store.dirty());
  const auto encrypted = StoredLearningPath(path);
  HANDLE reader = CreateFileW(encrypted.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(reader, INVALID_HANDLE_VALUE);
  auto shutdown =
      std::async(std::launch::async, [engine = std::move(engine)]() mutable { engine.reset(); });
  // The old destructor exhausts all three one-shot saves in about 100 ms.
  // Hold the sharing conflict beyond that window, then let shutdown complete.
  EXPECT_EQ(shutdown.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
  CloseHandle(reader);
  shutdown.get();
  EXPECT_FALSE(store.dirty());
  azookey::learning::LearningStore loaded(path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(loaded.Load());
  EXPECT_GT(loaded.Score("pending", "observation", kNowBase + 2), 0.0);
}

TEST(InferenceEngineTest, ObservationFlushDoesNotWaitOutReplaceBlocker) {
  ScopedTempDirectory directory;
  const auto path = directory.File("learning.tsv");
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  azookey::host::EngineConfig cfg;
  cfg.learning_flush_every_n = 1;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  // DEV-1639: check the retry budget each save is given rather than the wall
  // clock, which also counts encryption and disk I/O on a loaded runner. The
  // vector outlives the engine, whose destructor may flush through the hook.
  std::vector<std::chrono::milliseconds> save_budgets;
  auto engine = MakeEngine(store, cfg);
  engine->SetBeforeLearningSaveForTests(
      [&save_budgets](std::chrono::milliseconds budget) { save_budgets.push_back(budget); });
  engine->CommitObservation("first", "saved", kNowBase + 1);
  ASSERT_FALSE(store.dirty());
  const auto encrypted = StoredLearningPath(path);
  HANDLE reader = CreateFileW(encrypted.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(reader, INVALID_HANDLE_VALUE);
  testing::internal::CaptureStderr();
  engine->CommitObservation("pending", "observation", kNowBase + 2);
  (void)testing::internal::GetCapturedStderr();
  // The commit is answered after the flush, within the TIP's time limit, so it
  // must not spend the 500 ms retry budget that shutdown and explicit flushes
  // use: one attempt, and the blocked save stays dirty for the next flush.
  EXPECT_EQ(save_budgets,
            std::vector<std::chrono::milliseconds>(2, std::chrono::milliseconds::zero()));
  EXPECT_TRUE(store.dirty());
  EXPECT_TRUE(engine->last_error().has_value());
  CloseHandle(reader);
  save_budgets.clear();
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_EQ(save_budgets,
            std::vector<std::chrono::milliseconds>{azookey::learning::kTransientFileRetryBudget});
  EXPECT_FALSE(store.dirty());
  engine->SetBeforeLearningSaveForTests(nullptr);
}
#endif

// learning-data-management-spec section 11.1: a slow save is one warning with the time of each
// stage and nothing of what was learned; a save under the threshold logs nothing.
TEST(InferenceEngineTest, OnlyASlowLearningSaveLogsItsStages) {
  ScopedTempDirectory temp;
  const auto log_path = temp.File("host.log");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  const auto slow_lines = [&] {
    std::vector<std::string> lines;
    std::ifstream stream(log_path);
    for (std::string line; std::getline(stream, line);) {
      if (line.find("learning_save_slow") != std::string::npos) lines.push_back(line);
    }
    return lines;
  };
  BlockingLearningSaveCrypto crypto;
  azookey::learning::LearningStore store(temp.File("learning.tsv"), &crypto);
  azookey::host::EngineConfig cfg;
  cfg.learning_flush_every_n = 1;
  cfg.learning_flush_interval_sec = 1000;
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store,
                                        cfg, &logger);

  engine.SetSlowLearningSaveThresholdForTests(std::chrono::hours(1));
  engine.CommitObservation("ひみつ", "秘密", kNowBase + 1);
  ASSERT_FALSE(store.dirty());
  EXPECT_TRUE(slow_lines().empty());

  engine.SetSlowLearningSaveThresholdForTests(std::chrono::milliseconds(50));
  crypto.Arm(true);
  auto commit = std::async(std::launch::async,
                           [&] { engine.CommitObservation("ひみつ", "秘密", kNowBase + 2); });
  const bool entered = crypto.WaitUntilEntered(std::chrono::seconds(10));
  if (entered) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  crypto.Release();
  commit.get();
  ASSERT_TRUE(entered);
  const auto lines = slow_lines();
  ASSERT_EQ(lines.size(), 1u);
  const auto& line = lines.front();
  EXPECT_NE(line.find("\"level\":\"warn\""), std::string::npos) << line;
  EXPECT_NE(line.find("\"result\":\"error\""), std::string::npos) << line;
  const auto field = [&](const std::string& name) {
    const auto key = "\"" + name + "\":";
    const auto at = line.find(key);
    return at == std::string::npos ? -1.0 : std::stod(line.substr(at + key.size()));
  };
  for (const char* stage :
       {"prune_ms", "copy_ms", "prepare_ms", "serialize_ms", "lock_wait_ms", "verify_ms"})
    EXPECT_GE(field(stage), 0.0) << stage;
  EXPECT_GE(field("encrypt_ms"), 50.0) << line;
  EXPECT_GE(field("latency_ms"), field("encrypt_ms")) << line;
  for (const char* stage : {"write_ms", "flush_ms", "replace_ms", "cleanup_ms"})
    EXPECT_EQ(field(stage), 0.0) << "not reached: " << stage;
  EXPECT_EQ(line.find("ひみつ"), std::string::npos);
  EXPECT_EQ(line.find("秘密"), std::string::npos);
  EXPECT_EQ(line.find("learning.tsv"), std::string::npos);

  // An erasure saves outside the flush, and is measured the same way.
  engine.SetSlowLearningSaveThresholdForTests(std::chrono::milliseconds(0));
  EXPECT_EQ(engine.ForgetLearningPair("ひみつ", "秘密"),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  EXPECT_EQ(slow_lines().size(), 2u);
  engine.SetSlowLearningSaveThresholdForTests(std::chrono::hours(1));
}

// The same section: a save that runs too long names the stage it is in while it is still there,
// and one within the threshold is not reported.
TEST(InferenceEngineTest, AStalledLearningSaveNamesItsStageWhileItRuns) {
  ScopedTempDirectory temp;
  const auto log_path = temp.File("host.log");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  const auto stalled_lines = [&] {
    std::vector<std::string> lines;
    std::ifstream stream(log_path);
    for (std::string line; std::getline(stream, line);) {
      if (line.find("learning_save_stalled") != std::string::npos) lines.push_back(line);
    }
    return lines;
  };
  BlockingLearningSaveCrypto crypto;
  azookey::learning::LearningStore store(temp.File("learning.tsv"), &crypto);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store,
                                        {}, &logger);
  crypto.Arm(false);
  auto commit = std::async(std::launch::async,
                           [&] { engine.CommitObservation("ひみつ", "秘密", kNowBase + 1); });
  const bool entered = crypto.WaitUntilEntered(std::chrono::seconds(10));
  engine.SetStalledLearningSaveThresholdForTests(std::chrono::hours(1));
  engine.LogStalledLearningSave();
  const auto within = stalled_lines();
  engine.SetStalledLearningSaveThresholdForTests(std::chrono::milliseconds(0));
  engine.LogStalledLearningSave();
  const auto lines = stalled_lines();
  crypto.Release();
  commit.get();
  ASSERT_TRUE(entered);
  EXPECT_TRUE(within.empty());
  ASSERT_EQ(lines.size(), 1u);
  const auto& line = lines.front();
  EXPECT_NE(line.find("\"level\":\"warn\""), std::string::npos) << line;
  EXPECT_NE(line.find("\"stage\":\"encrypt\""), std::string::npos) << line;
  EXPECT_NE(line.find("\"latency_ms\":"), std::string::npos) << line;
  EXPECT_EQ(line.find("ひみつ"), std::string::npos);
  EXPECT_EQ(line.find("秘密"), std::string::npos);
  EXPECT_EQ(line.find("learning.tsv"), std::string::npos);
}

TEST(InferenceEngineTest, BurstStartFlushPersistsFirstObservationWithoutExplicitFlush) {
  const std::string path = TempPath("azookey_host_engine_learning_burst_start.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("reading", "surface", kNowBase + 1);
  EXPECT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_FALSE(store.dirty());

  azookey::learning::LearningStore loaded(path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(loaded.Load());
  EXPECT_GT(loaded.Score("reading", "surface", kNowBase + 1), 0.0);

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, BurstStartFlushIsRateLimitedWithinInterval) {
  const std::string path = TempPath("azookey_host_engine_learning_burst_rate_limit.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.learning_alpha = 0.8;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1000;
  cfg.learning_min_weight = 0.0;
  auto engine = MakeEngine(store, cfg);

  engine->CommitObservation("first", "saved", kNowBase + 1);
  ASSERT_TRUE(std::filesystem::exists(StoredLearningPath(path)));
  ASSERT_EQ(RemoveProtectedStoreFile(path), 0);

  engine->CommitObservation("second", "pending", kNowBase + 2);
  EXPECT_FALSE(std::filesystem::exists(StoredLearningPath(path)));
  EXPECT_TRUE(store.dirty());

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, UserDictionaryInjection) {
  const char* lpath = "azookey_host_engine_user_dict_learn.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string udict_path =
      (std::filesystem::temp_directory_path() / "azookey_host_engine_user.json").string();
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  azookey::learning::UserWord w;
  w.word = "azooKey";
  w.ruby = "あずきい";
  dict.Add(w);
  engine->SetUserDictionary(&dict);

  auto cands = engine->QueryCandidates("あずきい", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "azooKey");
  EXPECT_EQ(cands.front().source, azookey::core::CandidateSource::UserDictionary);
  EXPECT_NE(cands.front().debug_info.find("user-dict"), std::string::npos);

  // Removing the user word makes it disappear from results.
  ASSERT_TRUE(dict.Remove("azooKey", "あずきい"));
  auto cands2 = engine->QueryCandidates("あずきい", "", kNowBase);
  for (const auto& c : cands2) {
    EXPECT_NE(c.surface, "azooKey");
  }

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, UserDictionarySwitchControlsCandidatesPredictionsAndReverseConversion) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::UserDictionary dictionary(temp.File("user.json"),
                                               &azookey::learning::test::Crypto());
  azookey::learning::UserWord word;
  word.word = "試験専用語";
  word.ruby = "しけんせんようご";
  ASSERT_TRUE(dictionary.Add(word));
  azookey::host::EngineConfig config;
  config.dictionary.user_dictionary_enabled = false;
  auto engine = MakeEngine(store, config);
  engine->SetUserDictionary(&dictionary);
  const auto contains_word = [&](const auto& candidates) {
    return std::any_of(candidates.begin(), candidates.end(),
                       [&](const auto& candidate) { return candidate.surface == word.word; });
  };
  EXPECT_FALSE(contains_word(engine->QueryCandidates(word.ruby, "", kNowBase)));
  EXPECT_FALSE(contains_word(engine->QueryPredictions("しけん", "", kNowBase)));
  EXPECT_TRUE(engine->ReverseConvert(word.word, kNowBase).empty());
  EXPECT_EQ(dictionary.Size(), 1u);

  config.dictionary.user_dictionary_enabled = true;
  engine->ApplyConfig(config);
  EXPECT_TRUE(contains_word(engine->QueryCandidates(word.ruby, "", kNowBase)));
  EXPECT_TRUE(contains_word(engine->QueryPredictions("しけん", "", kNowBase)));
  EXPECT_EQ(engine->ReverseConvert(word.word, kNowBase), word.ruby);

  config.dictionary.user_dictionary_enabled = false;
  engine->ApplyConfig(config);
  EXPECT_FALSE(contains_word(engine->QueryCandidates(word.ruby, "", kNowBase)));
  EXPECT_FALSE(contains_word(engine->QueryPredictions("しけん", "", kNowBase)));
  EXPECT_TRUE(engine->ReverseConvert(word.word, kNowBase).empty());
  EXPECT_EQ(dictionary.Size(), 1u);
}

TEST(InferenceEngineTest, AddUserWordReloadsDiskBeforeSaving) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_reload_add.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_reload_add.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::learning::UserWord external;
  external.word = "External";
  external.ruby = "external";
  {
    azookey::learning::UserDictionary writer(udict_path, &azookey::learning::test::Crypto());
    ASSERT_TRUE(writer.Load());
    writer.Add(external);
    ASSERT_TRUE(writer.Save());
  }

  azookey::learning::UserWord added;
  added.word = "Added";
  added.ruby = "added";
  ASSERT_TRUE(engine->AddUserWord(added));

  azookey::learning::UserDictionary loaded(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(loaded.Load());
  EXPECT_EQ(loaded.Lookup("external").size(), 1u);
  EXPECT_EQ(loaded.Lookup("added").size(), 1u);

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, RemoveUserWordReloadsDiskBeforeSaving) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_reload_remove.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_reload_remove.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::learning::UserWord external;
  external.word = "External";
  external.ruby = "external";
  {
    azookey::learning::UserDictionary writer(udict_path, &azookey::learning::test::Crypto());
    ASSERT_TRUE(writer.Load());
    writer.Add(external);
    ASSERT_TRUE(writer.Save());
  }

  ASSERT_TRUE(engine->RemoveUserWord("External", "external"));

  azookey::learning::UserDictionary loaded(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(loaded.Load());
  EXPECT_TRUE(loaded.Lookup("external").empty());

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1568: an edit that waits for another holder of the user dictionary file
// lock must not hold the state lock that handshakes and queries take.
TEST(InferenceEngineTest, UserWordEditWaitingForTheFileLockDoesNotBlockQueries) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_lock_wait.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_lock_wait.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::learning::FileLockFailure failure;
  auto holder = azookey::learning::AcquireExclusiveFileLockForPath(udict_path, failure);
  ASSERT_TRUE(holder.has_value());
  azookey::learning::UserWord word;
  word.word = "Waited";
  word.ruby = "waited";
  std::promise<void> started;
  auto started_future = started.get_future();
  auto added = std::async(std::launch::async, [&] {
    started.set_value();
    return engine->AddUserWord(word);
  });
  started_future.wait();
  // This thread releases the file lock only after both calls return. An edit
  // that held the state lock while waiting would block them until its lock
  // wait timed out, and the add would then fail.
  (void)engine->model_loaded();
  (void)engine->QueryCandidates("にほん", "", kNowBase);
  EXPECT_EQ(added.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  holder.reset();
  EXPECT_TRUE(added.get());
  EXPECT_EQ(dict.Lookup("waited").size(), 1u);

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1572: the budget covers the file lock wait. A zero budget makes the
// wait a single attempt, so no test time is spent waiting.
TEST(InferenceEngineTest, UserWordEditFailsBusyWhenTheFileLockOutlastsItsBudget) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_busy_lock.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_busy_lock.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::learning::FileLockFailure failure;
  auto holder = azookey::learning::AcquireExclusiveFileLockForPath(udict_path, failure);
  ASSERT_TRUE(holder.has_value());
  azookey::learning::UserWord word;
  word.word = "Busy";
  word.ruby = "busy";
  std::atomic<bool> reached_file_lock{false};
  engine->SetBeforeUserDictionaryFileLockForTests([&] { reached_file_lock = true; });
  azookey::host::UserDictionaryEditReport report;
  azookey::host::UserDictionaryEditOptions options;
  options.wait_budget = std::chrono::milliseconds::zero();
  options.report = &report;
  // The file lock is a mutex its owner may re-enter, so the edit runs on
  // another thread than the holder.
  EXPECT_FALSE(
      std::async(std::launch::async, [&] { return engine->AddUserWord(word, options); }).get());
  holder.reset();

  // Busy at the file lock, not at the writer mutex.
  EXPECT_TRUE(reached_file_lock);
  EXPECT_EQ(report.result, azookey::host::UserDictionaryEditResult::Busy);
  EXPECT_EQ(report.save_ms, 0.0);
  EXPECT_TRUE(dict.Lookup("busy").empty());
  EXPECT_FALSE(std::filesystem::exists(dict.storage_path()));
  ASSERT_TRUE(engine->last_error().has_value());
  EXPECT_EQ(*engine->last_error(), "user dictionary busy");

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1572: the budget also covers the queue behind this Host's other edits.
TEST(InferenceEngineTest, UserWordEditFailsBusyBehindAnotherEditPastItsBudget) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_busy_writer.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_busy_writer.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  std::promise<void> first_waiting;
  std::promise<void> release_first;
  auto release_first_future = release_first.get_future().share();
  std::once_flag once;
  engine->SetBeforeUserDictionaryFileLockForTests([&] {
    std::call_once(once, [&] {
      first_waiting.set_value();
      release_first_future.wait();
    });
  });
  azookey::learning::UserWord first;
  first.word = "First";
  first.ruby = "first";
  auto first_added = std::async(std::launch::async, [&] { return engine->AddUserWord(first); });
  first_waiting.get_future().wait();

  azookey::learning::UserWord second;
  second.word = "Second";
  second.ruby = "second";
  azookey::host::UserDictionaryEditReport report;
  azookey::host::UserDictionaryEditOptions options;
  options.wait_budget = std::chrono::milliseconds::zero();
  options.report = &report;
  EXPECT_FALSE(engine->AddUserWord(second, options));
  EXPECT_EQ(report.result, azookey::host::UserDictionaryEditResult::Busy);
  EXPECT_EQ(report.lock_wait_ms, 0.0);

  release_first.set_value();
  EXPECT_TRUE(first_added.get());
  EXPECT_EQ(dict.Lookup("first").size(), 1u);
  EXPECT_TRUE(dict.Lookup("second").empty());

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1572: an edit whose budget ran out while it held both locks gives up
// before saving, so a CLI that has stopped waiting never sees it land later.
TEST(InferenceEngineTest, UserWordEditPastItsBudgetDoesNotSave) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_past_budget.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_past_budget.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::learning::UserWord word;
  word.word = "Late";
  word.ruby = "late";
  azookey::host::UserDictionaryEditReport report;
  azookey::host::UserDictionaryEditOptions options;
  options.received = std::chrono::steady_clock::now() - std::chrono::hours(1);
  options.report = &report;
  // Nothing else holds either lock: the edit takes both and gives up before saving.
  std::atomic<bool> reached_file_lock{false};
  engine->SetBeforeUserDictionaryFileLockForTests([&] { reached_file_lock = true; });
  EXPECT_FALSE(engine->AddUserWord(word, options));
  EXPECT_TRUE(reached_file_lock);
  EXPECT_EQ(report.result, azookey::host::UserDictionaryEditResult::Busy);
  EXPECT_EQ(report.save_ms, 0.0);
  EXPECT_TRUE(dict.Lookup("late").empty());
  EXPECT_FALSE(std::filesystem::exists(dict.storage_path()));

  // Within its budget the same edit saves and reports each stage.
  options.received = std::chrono::steady_clock::now();
  EXPECT_TRUE(engine->AddUserWord(word, options));
  EXPECT_EQ(report.result, azookey::host::UserDictionaryEditResult::Ok);
  EXPECT_GE(report.total_ms, report.save_ms);
  EXPECT_EQ(dict.Lookup("late").size(), 1u);

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1572: an edit skips reloading the file this Host saved last, and still
// reloads one that another writer replaced since.
TEST(InferenceEngineTest, UserWordEditSkipsTheReloadOnlyWhileTheFileIsUnchanged) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_skip_reload.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_skip_reload.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::host::UserDictionaryEditReport report;
  azookey::host::UserDictionaryEditOptions options;
  options.report = &report;
  ASSERT_TRUE(engine->AddUserWord({"First", "first"}, options));
  options.received = std::chrono::steady_clock::now();
  ASSERT_TRUE(engine->AddUserWord({"Second", "second"}, options));
  EXPECT_TRUE(report.load_skipped);

  {
    azookey::learning::UserDictionary writer(udict_path, &azookey::learning::test::Crypto());
    ASSERT_TRUE(writer.Load());
    writer.Add({"External", "external"});
    ASSERT_TRUE(writer.Save());
  }
  options.received = std::chrono::steady_clock::now();
  ASSERT_TRUE(engine->AddUserWord({"Third", "third"}, options));
  EXPECT_FALSE(report.load_skipped);

  azookey::learning::UserDictionary loaded(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(loaded.Load());
  EXPECT_EQ(loaded.Size(), 4u);
  EXPECT_EQ(loaded.Lookup("external").size(), 1u);

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1572: an edit waiting for the file lock holds neither the state lock
// nor the learning history lock, so commits are recorded meanwhile.
TEST(InferenceEngineTest, UserWordEditWaitingForTheFileLockDoesNotBlockCommits) {
  const std::string lpath = TempPath("azookey_host_engine_user_dict_commit_wait.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_user_dict_commit_wait.json");
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);

  azookey::learning::FileLockFailure failure;
  auto holder = azookey::learning::AcquireExclusiveFileLockForPath(udict_path, failure);
  ASSERT_TRUE(holder.has_value());
  std::promise<void> waiting;
  engine->SetBeforeUserDictionaryFileLockForTests([&] { waiting.set_value(); });
  azookey::learning::UserWord word;
  word.word = "Waited";
  word.ruby = "waited";
  auto added = std::async(std::launch::async, [&] { return engine->AddUserWord(word); });
  waiting.get_future().wait();
  // This thread releases the file lock only after the commit returns.
  EXPECT_TRUE(engine->CommitObservation("にほん", "日本", kNowBase, "dev-1572-commit"));
  EXPECT_EQ(added.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  holder.reset();
  EXPECT_TRUE(added.get());
  EXPECT_EQ(dict.Lookup("waited").size(), 1u);

  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

// DEV-1572: an import waiting for the user dictionary file lock does not hold
// the state lock, and publishes the merged dictionary once it is saved.
TEST(InferenceEngineTest, ImportWaitingForTheUserDictionaryFileLockDoesNotBlockQueries) {
  const std::string lpath = TempPath("azookey_host_engine_import_lock_wait.tsv");
  const std::string udict_path = TempPath("azookey_host_engine_import_lock_wait.json");
  const auto archive = std::filesystem::path(TempPath("azookey_host_engine_import_lock_wait.zip"));
  RemoveProtectedStoreFile(lpath);
  RemoveProtectedStoreFile(udict_path);
  std::filesystem::remove(archive);

  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  engine->SetBackupCrypto(&azookey::learning::test::Crypto());
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(dict.Load());
  engine->SetUserDictionary(&dict);
  azookey::learning::UserWord word;
  word.word = "Imported";
  word.ruby = "imported";
  ASSERT_TRUE(engine->AddUserWord(word));
  const std::vector<azookey::host::LearningDataStore> selected{
      azookey::host::LearningDataStore::UserDictionary};
  ASSERT_EQ(engine->ExportLearningData(selected, archive, true, {}).error,
            azookey::host::BackupError::None);
  ASSERT_TRUE(engine->RemoveUserWord("Imported", "imported"));

  azookey::learning::FileLockFailure failure;
  auto holder = azookey::learning::AcquireExclusiveFileLockForPath(udict_path, failure);
  ASSERT_TRUE(holder.has_value());
  std::promise<void> waiting;
  engine->SetBeforeUserDictionaryFileLockForTests([&] { waiting.set_value(); });
  auto imported = std::async(std::launch::async, [&] {
    return engine->ImportLearningData(selected, archive,
                                      azookey::learning::ImportConflictPolicy::Merge);
  });
  waiting.get_future().wait();
  // This thread releases the file lock only after both calls return.
  (void)engine->model_loaded();
  // The import swaps the dictionary under the engine's lock, so ask the engine, not `dict`.
  const auto suggests_imported = [&] {
    const auto candidates = engine->QueryCandidates("imported", "", kNowBase);
    return std::any_of(candidates.begin(), candidates.end(),
                       [](const auto& candidate) { return candidate.surface == "Imported"; });
  };
  EXPECT_FALSE(suggests_imported());
  EXPECT_EQ(imported.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  holder.reset();
  EXPECT_EQ(imported.get().error, azookey::host::BackupError::None);
  EXPECT_TRUE(suggests_imported());
  EXPECT_EQ(dict.Lookup("imported").size(), 1u);
  azookey::learning::UserDictionary loaded(udict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(loaded.Load());
  EXPECT_EQ(loaded.Lookup("imported").size(), 1u);

  std::filesystem::remove(archive);
  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, CancelEarlyReturn) {
  const char* lpath = "azookey_host_engine_cancel.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  std::atomic<bool> cancel{true};
  auto cands = engine->QueryCandidates("にほん", "", kNowBase, &cancel);
  EXPECT_TRUE(cands.empty());

  cancel.store(false);
  auto cands2 = engine->QueryCandidates("にほん", "", kNowBase, &cancel);
  EXPECT_FALSE(cands2.empty());

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LegacyOverloadStillWorks) {
  const char* lpath = "azookey_host_engine_legacy.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  // Three-argument overload exists for backwards compatibility with main.cpp
  // and the existing bench harness.
  auto cands = engine->QueryCandidates("わたし", "", kNowBase);
  EXPECT_FALSE(cands.empty());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, RerankerFailureFallsBackToRawCandidates) {
  ThrowingLearningStore store;
  auto engine = MakeEngine(store);

  auto candidates = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(candidates.empty());
  EXPECT_EQ(candidates.front().surface, "日本");
  ASSERT_TRUE(engine->last_error().has_value());
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_EQ(*engine->last_error(), "reranker failed");
  EXPECT_EQ(engine->last_error()->find("private-score-failure"), std::string::npos);

  auto predictions = engine->QueryPredictions("にほん", "", kNowBase);
  ASSERT_FALSE(predictions.empty());
  EXPECT_NE(predictions.front().debug_info.find("predict"), std::string::npos);

  auto corrections = engine->QueryCorrections("にほん", "", "日本", kNowBase);
  ASSERT_FALSE(corrections.empty());
  EXPECT_NE(corrections.front().surface, "日本");
  ASSERT_TRUE(engine->last_error().has_value());
  EXPECT_NE(engine->last_error()->find("reranker failed"), std::string::npos);
}

TEST(InferenceEngineTest, PredictionsPrependLearningDeduplicateAndCapDisplayCount) {
  const auto path = TempPath("azookey_host_prediction_learning.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  store.Observe("にほんご", "日本語", 5.0, kNowBase);
  store.Observe("にほんじん", "日本人", 4.0, kNowBase);
  store.Observe("にほんしゅ", "日本酒", 3.0, kNowBase);
  store.Observe("にほんしょ", "日本書", 2.0, kNowBase);

  std::vector<azookey::core::Candidate> converter_predictions = {
      {"日本語", "にほんご", 100.0, azookey::core::CandidateSource::Model, "duplicate"},
      {"モデル1", "もでる1", 4.0, azookey::core::CandidateSource::Model, "model-1"},
      {"モデル2", "もでる2", 3.0, azookey::core::CandidateSource::Model, "model-2"},
      {"モデル3", "もでる3", 2.0, azookey::core::CandidateSource::Model, "model-3"},
  };
  azookey::host::EngineConfig config;
  config.prediction_learning_max_entries = 3;
  auto engine = std::make_unique<azookey::host::InferenceEngine>(
      std::make_unique<PredictionConverter>(std::move(converter_predictions)), &store, config);

  const auto predictions = engine->QueryPredictions("にほん", "", kNowBase);
  ASSERT_EQ(predictions.size(), 5u);
  EXPECT_EQ(predictions[0].surface, "日本語");
  EXPECT_EQ(predictions[1].surface, "日本人");
  EXPECT_EQ(predictions[2].surface, "日本酒");
  EXPECT_EQ(predictions[3].surface, "モデル1");
  EXPECT_EQ(predictions[4].surface, "モデル2");
  EXPECT_EQ(predictions[0].reading, "にほんご");
  EXPECT_EQ(predictions[0].source, azookey::core::CandidateSource::Learning);
  EXPECT_EQ(std::count_if(predictions.begin(), predictions.end(),
                          [](const auto& candidate) { return candidate.surface == "日本語"; }),
            1);

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, PredictionsExcludeExactReadingAndApplyUpdatedLearningConfig) {
  const auto path = TempPath("azookey_host_prediction_exact.tsv");
  RemoveProtectedStoreFile(path);
  azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
  store.Observe("にほん", "完全一致", 10.0, kNowBase);
  store.Observe("にほんご", "日本語", 1.0, kNowBase);
  store.Observe("にほんじん", "日本人", 0.5, kNowBase);

  azookey::host::EngineConfig config;
  config.prediction_learning_max_entries = 3;
  auto engine = std::make_unique<azookey::host::InferenceEngine>(
      std::make_unique<PredictionConverter>(std::vector<azookey::core::Candidate>{}), &store,
      config);

  azookey::host::EngineConfig updated = config;
  updated.prediction_learning_max_entries = 2;
  updated.prediction_learning_min_score = 0.75;
  engine->ApplyConfig(updated);
  const auto predictions = engine->QueryPredictions("にほん", "", kNowBase);
  ASSERT_EQ(predictions.size(), 1u);
  EXPECT_EQ(predictions.front().surface, "日本語");
  EXPECT_EQ(predictions.front().reading, "にほんご");

  engine.reset();
  RemoveProtectedStoreFile(path);
}

TEST(InferenceEngineTest, LoadModelFallbackWithoutPath) {
  const char* lpath = "azookey_host_engine_load_empty.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const auto result = engine->LoadModelWithResult();
  EXPECT_TRUE(result.ok);
  EXPECT_FALSE(result.error.has_value());
  EXPECT_FALSE(engine->model_loaded());
  EXPECT_FALSE(engine->last_error().has_value());
  EXPECT_TRUE(engine->config().model_path.empty());

  auto cands = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "日本");

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadModelRecordsOptionsAndMissingPath) {
  const char* lpath = "azookey_host_engine_load_missing.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  azookey::host::EngineConfig config;
  config.inference_threads = 6;
  auto engine = MakeEngine(store, config);

  azookey::host::ModelLoadOptions options;
  options.path = "azookey_missing_zenzai_model.gguf";
  options.backend = azookey::host::BackendKind::Cuda;
  options.n_gpu_layers = 35;

  const auto result = engine->LoadModelWithResult(options);
  EXPECT_FALSE(result.ok);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_NE(result.error->find("model file"), std::string::npos);
  EXPECT_EQ(result.error, engine->last_error());
  EXPECT_EQ(engine->backend(), azookey::host::BackendKind::Cuda);
  EXPECT_EQ(engine->config().model_path, options.path);
  ASSERT_TRUE(engine->config().n_gpu_layers.has_value());
  EXPECT_EQ(engine->config().n_gpu_layers.value(), 35);
  EXPECT_EQ(engine->config().inference_threads, 6);
  EXPECT_FALSE(engine->model_loaded());

  auto cands = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "日本");

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, ResolvedPowerProfileThreadsSurviveRuntimeAndModelReloads) {
  using namespace azookey::host;
  azookey::learning::LearningStore store(TempPath("azookey_power_profile_reload.tsv"),
                                         &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  RuntimeSettings settings;
  int queries = 0;
  PowerSource source = PowerSource::Ac;
  const auto provider = [&] {
    ++queries;
    return InferenceThreadEnvironment{source, 6};
  };
  for (const auto next_source : {PowerSource::Ac, PowerSource::Battery, PowerSource::Unknown}) {
    source = next_source;
    const int32_t expected = source == PowerSource::Ac ? 6 : source == PowerSource::Battery ? 2 : 4;
    const auto next =
        ApplyRuntimeSettingsToEngineConfig(engine->config(), settings, BackendKind::Cpu, provider);
    engine->ApplyConfig(next);
    EXPECT_EQ(engine->config().inference_threads, expected);
    const int queries_before_reload = queries;
    source = PowerSource::Battery;
    ASSERT_TRUE(engine->LoadModelWithResult().ok);
    EXPECT_EQ(engine->config().inference_threads, expected);
    ModelLoadOptions options;
    ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
    EXPECT_EQ(engine->config().inference_threads, expected);
    EXPECT_EQ(queries, queries_before_reload);
  }
  EXPECT_EQ(queries, 3);
}

TEST(InferenceEngineTest, StartModelPreloadKeepsFallbackResponsiveWhileLoadIsPending) {
  using namespace std::chrono_literals;

  const char* lpath = "azookey_host_engine_preload_pending.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  std::promise<void> probe_entered_promise;
  auto probe_entered = probe_entered_promise.get_future();
  std::promise<void> release_probe_promise;
  auto release_probe = release_probe_promise.get_future();

  azookey::host::ModelLoadOptions options;
  options.path = "azookey_missing_preload_pending_zenzai.gguf";
  options.backend = azookey::host::BackendKind::Cpu;
  options.before_probe_for_tests = [&]() {
    probe_entered_promise.set_value();
    (void)release_probe.wait_for(1s);
  };

  EXPECT_TRUE(engine->StartModelPreload(options));
  EXPECT_TRUE(engine->model_preload_in_progress());
  const bool preload_entered = probe_entered.wait_for(1s) == std::future_status::ready;
  EXPECT_TRUE(preload_entered);
  const auto preload_health = engine->health_snapshot();
  EXPECT_TRUE(preload_health.model_preload_in_progress);
  EXPECT_FALSE(preload_health.model_loaded);
  EXPECT_FALSE(preload_health.last_error.has_value());

  auto next_config = engine->config();
  next_config.learning_alpha = 0.42;
  engine->ApplyConfig(next_config);

  auto query_future = std::async(
      std::launch::async, [&engine]() { return engine->QueryCandidates("にほん", "", kNowBase); });
  EXPECT_EQ(query_future.wait_for(100ms), std::future_status::ready);
  const auto cands = query_future.get();
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "日本");

  release_probe_promise.set_value();
  engine->WaitForModelPreload();
  EXPECT_FALSE(engine->model_preload_in_progress());
  EXPECT_FALSE(engine->model_loaded());
  EXPECT_DOUBLE_EQ(engine->config().learning_alpha, 0.42);
  ASSERT_TRUE(engine->last_error().has_value());
  EXPECT_NE(engine->last_error()->find("model file"), std::string::npos);
  const auto failed_health = engine->health_snapshot();
  EXPECT_FALSE(failed_health.model_preload_in_progress);
  EXPECT_FALSE(failed_health.model_loaded);
  EXPECT_EQ(failed_health.model_path, options.path);
  ASSERT_TRUE(failed_health.last_error.has_value());
  EXPECT_NE(failed_health.last_error->find("model file"), std::string::npos);

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, ProbeZenzaiGgufModelRejectsMissingPath) {
  const std::string model_path = TempPath("azookey_probe_missing_zenzai.gguf");
  std::remove(model_path.c_str());

  const auto result = azookey::host::ProbeZenzaiGgufModel(model_path);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.info.path, model_path);
  EXPECT_NE(result.error.find("model file"), std::string::npos);
  EXPECT_FALSE(result.runtime);
}

TEST(InferenceEngineTest, ProbeZenzaiGgufModelAcceptsMinimalHeader) {
  const std::string model_path = TempPath("azookey_probe_minimal_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  const auto result = azookey::host::ProbeZenzaiGgufModel(model_path);
  EXPECT_TRUE(result.ok);
  EXPECT_EQ(result.info.path, model_path);
  EXPECT_EQ(result.info.file_size_bytes, 8u);
  EXPECT_EQ(result.info.gguf_version, 3u);
  EXPECT_TRUE(result.error.empty());
  EXPECT_FALSE(result.runtime);

  std::remove(model_path.c_str());
}

TEST(InferenceEngineTest, ProbeZenzaiGgufModelKeepsNonAsciiPathAsUtf8) {
  // UTF-8 bytes for 日本語モデル.gguf, written as escapes so the fixture pins the
  // bytes that --model and model.selectedPath deliver.
  constexpr const char* kModelName =
      "azookey_probe_\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x83\xa2\xe3\x83\x87\xe3\x83\xab.gguf";
  const auto model_file =
      std::filesystem::temp_directory_path() / azookey::core::Utf8Path(kModelName);
  std::filesystem::remove(model_file);
  WriteMinimalGguf(model_file);
  // path::string() would encode with the active code page on Windows.
  const auto model_path = azookey::core::PathToUtf8(model_file);

  const auto result = azookey::host::ProbeZenzaiGgufModel(model_path);
  EXPECT_TRUE(result.ok) << result.error;
  EXPECT_EQ(result.info.path, model_path);
  EXPECT_EQ(result.info.file_size_bytes, 8u);
  EXPECT_EQ(result.info.gguf_version, 3u);

  std::filesystem::remove(model_file);
}

TEST(InferenceEngineTest, LoadModelAcceptsNonAsciiUtf8Path) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_load_non_ascii.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  // UTF-8 bytes for 日本語モデル.gguf.
  constexpr const char* kModelName =
      "azookey_load_\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x83\xa2\xe3\x83\x87\xe3\x83\xab.gguf";
  const auto model_file =
      std::filesystem::temp_directory_path() / azookey::core::Utf8Path(kModelName);
  std::filesystem::remove(model_file);
  WriteMinimalGguf(model_file);

  azookey::host::ModelLoadOptions options;
  options.path = azookey::core::PathToUtf8(model_file);
  options.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(options);

  const auto result = engine->LoadModelWithResult(options);
  EXPECT_TRUE(result.ok) << result.error.value_or("");
  EXPECT_TRUE(engine->model_loaded());
  EXPECT_EQ(engine->config().model_path, options.path);

  std::filesystem::remove(model_file);
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, ProbeZenzaiGgufModelClassifiesUnsupportedVersion) {
  const std::string model_path = TempPath("azookey_probe_unsupported_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path, 99);

  const auto result = azookey::host::ProbeZenzaiGgufModel(model_path);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.info.path, model_path);
  EXPECT_EQ(result.info.file_size_bytes, 8u);
  EXPECT_EQ(result.info.gguf_version, 99u);
  EXPECT_EQ(result.error, "unsupported GGUF version: 99");
  EXPECT_FALSE(result.runtime);

  std::remove(model_path.c_str());
}

#if AZOOKEY_WITH_LLAMA_CPP
TEST(InferenceEngineTest, RealLlamaLoadFailureSurfacesDetailedDiagnostic) {
  const char* lpath = "azookey_host_engine_load_diagnostic.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_invalid_llama_model.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cpu;
  const auto result = engine->LoadModelWithResult(options);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);

  EXPECT_FALSE(result.ok);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_EQ(*result.error, "CPU: model_init_failed");
  const auto health = engine->health_snapshot();
  ASSERT_TRUE(health.last_error.has_value());
  EXPECT_EQ(health.last_error, result.error);
}

// Spec 5.1: a mapped load that llama.cpp rejects is tried once more as a read
// load, and the failure still comes back as an error rather than a crash.
TEST(InferenceEngineTest, RealLlamaMappedLoadFailureRetriesOnceWithoutMmap) {
  const std::string model_path = TempPath("azookey_mmap_retry_model.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ZenzaiRuntimeOptions options;
  const auto mapped = azookey::host::LoadZenzaiGgufModel(model_path, options);
  options.use_mmap = false;
  const auto read = azookey::host::LoadZenzaiGgufModel(model_path, options);
  std::remove(model_path.c_str());

  EXPECT_FALSE(mapped.ok);
  EXPECT_FALSE(mapped.runtime);
  EXPECT_FALSE(mapped.mmap.used_mmap);
  EXPECT_EQ(mapped.mmap.fallback, azookey::host::MmapFallbackReason::Load);
  EXPECT_EQ(mapped.error.rfind("llama.cpp model load failed", 0), 0u) << mapped.error;

  EXPECT_FALSE(read.ok);
  EXPECT_FALSE(read.mmap.fallback.has_value());
}

#ifdef AZOOKEY_AI_TEST_MODEL
TEST(InferenceEngineTest, RealModelLoadsThroughTheMapping) {
  const auto loaded = azookey::host::LoadZenzaiGgufModel(AZOOKEY_AI_TEST_MODEL,
                                                         azookey::host::ZenzaiRuntimeOptions{});
  ASSERT_TRUE(loaded.ok) << loaded.error;
  EXPECT_TRUE(loaded.mmap.used_mmap);
  EXPECT_FALSE(loaded.mmap.fallback.has_value());
}

TEST(InferenceEngineTest, RealZenzModelInfersZenzV3PromptFormat) {
  const auto loaded = azookey::host::LoadZenzaiGgufModel(AZOOKEY_AI_TEST_MODEL,
                                                         azookey::host::ZenzaiRuntimeOptions{});
  ASSERT_TRUE(loaded.ok) << loaded.error;
  EXPECT_EQ(loaded.info.prompt_format, azookey::host::ZenzaiPromptFormat::ZenzV3);
}
#endif
#endif

TEST(InferenceEngineTest, ResolvesOnlyZenzaiCustomPreTokenizerToUpstreamGpt2) {
  const auto resolved =
      azookey::host::ResolveZenzaiPreTokenizerOverride("gpt2-small-japanese-char");
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(*resolved, "gpt-2");

  EXPECT_FALSE(azookey::host::ResolveZenzaiPreTokenizerOverride("gpt-2").has_value());
  EXPECT_FALSE(azookey::host::ResolveZenzaiPreTokenizerOverride("default").has_value());
  EXPECT_FALSE(azookey::host::ResolveZenzaiPreTokenizerOverride("").has_value());
}

TEST(InferenceEngineTest, ResolvesOnlyMisdeclaredZenzaiEosFromVocabulary) {
  const std::vector<std::string> shifted_vocabulary{"[PAD]", "unused", "<s>", "unused-2", "</s>"};
  const auto resolved = azookey::host::ResolveZenzaiEosTokenOverride(2, shifted_vocabulary);
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(*resolved, 4u);

  EXPECT_FALSE(azookey::host::ResolveZenzaiEosTokenOverride(4, shifted_vocabulary).has_value());
  EXPECT_FALSE(azookey::host::ResolveZenzaiEosTokenOverride(1, shifted_vocabulary).has_value());
  EXPECT_FALSE(azookey::host::ResolveZenzaiEosTokenOverride(99, shifted_vocabulary).has_value());
  EXPECT_FALSE(azookey::host::ResolveZenzaiEosTokenOverride(
                   2, std::vector<std::string>{"[PAD]", "unused", "<s>"})
                   .has_value());
}

TEST(InferenceEngineTest, BuildsPreTokenizerKvOverrideForZenzaiGguf) {
  azookey::host::ZenzaiTokenizerMetadata metadata;
  metadata.pre_tokenizer = "gpt2-small-japanese-char";

  const auto overrides = azookey::host::BuildZenzaiKvOverrides(metadata);

  ASSERT_EQ(overrides.size(), 1u);
  EXPECT_EQ(overrides[0].key, "tokenizer.ggml.pre");
  EXPECT_EQ(overrides[0].type, azookey::host::ZenzaiKvOverride::Type::String);
  EXPECT_EQ(overrides[0].string_value, "gpt-2");
}

TEST(InferenceEngineTest, BuildsNoPreTokenizerKvOverrideForOtherGguf) {
  azookey::host::ZenzaiTokenizerMetadata known_pre_tokenizer;
  known_pre_tokenizer.pre_tokenizer = "gpt-2";
  EXPECT_TRUE(azookey::host::BuildZenzaiKvOverrides(known_pre_tokenizer).empty());

  azookey::host::ZenzaiTokenizerMetadata unrelated_pre_tokenizer;
  unrelated_pre_tokenizer.pre_tokenizer = "llama-bpe";
  EXPECT_TRUE(azookey::host::BuildZenzaiKvOverrides(unrelated_pre_tokenizer).empty());

  // A GGUF that declares no pre-tokenizer at all is loaded as-is.
  EXPECT_TRUE(
      azookey::host::BuildZenzaiKvOverrides(azookey::host::ZenzaiTokenizerMetadata{}).empty());
}

TEST(InferenceEngineTest, BuildsPreTokenizerAndEosKvOverridesInLoadOrder) {
  azookey::host::ZenzaiTokenizerMetadata metadata;
  metadata.pre_tokenizer = "gpt2-small-japanese-char";
  metadata.eos_token_id = 2;
  metadata.vocabulary = {"[PAD]", "unused", "<s>", "unused-2", "</s>"};

  const auto overrides = azookey::host::BuildZenzaiKvOverrides(metadata);

  ASSERT_EQ(overrides.size(), 2u);
  EXPECT_EQ(overrides[0].key, "tokenizer.ggml.pre");
  EXPECT_EQ(overrides[0].type, azookey::host::ZenzaiKvOverride::Type::String);
  EXPECT_EQ(overrides[0].string_value, "gpt-2");
  EXPECT_EQ(overrides[1].key, "tokenizer.ggml.eos_token_id");
  EXPECT_EQ(overrides[1].type, azookey::host::ZenzaiKvOverride::Type::Int);
  EXPECT_EQ(overrides[1].int_value, 4);
}

TEST(InferenceEngineTest, BuildsOnlyEosKvOverrideWhenPreTokenizerIsUpstream) {
  azookey::host::ZenzaiTokenizerMetadata metadata;
  metadata.pre_tokenizer = "gpt-2";
  metadata.eos_token_id = 2;
  metadata.vocabulary = {"[PAD]", "unused", "<s>", "unused-2", "</s>"};

  const auto overrides = azookey::host::BuildZenzaiKvOverrides(metadata);

  ASSERT_EQ(overrides.size(), 1u);
  EXPECT_EQ(overrides[0].key, "tokenizer.ggml.eos_token_id");
  EXPECT_EQ(overrides[0].type, azookey::host::ZenzaiKvOverride::Type::Int);
  EXPECT_EQ(overrides[0].int_value, 4);
}

TEST(InferenceEngineTest, BuildsNoKvOverrideWhenEosIsDeclaredCorrectly) {
  azookey::host::ZenzaiTokenizerMetadata metadata;
  metadata.pre_tokenizer = "gpt-2";
  metadata.eos_token_id = 4;
  metadata.vocabulary = {"[PAD]", "unused", "<s>", "unused-2", "</s>"};

  EXPECT_TRUE(azookey::host::BuildZenzaiKvOverrides(metadata).empty());
}

namespace {
// GGUF token types (llama.h llama_token_type).
constexpr int32_t kNormalTokenType = 1;
constexpr int32_t kControlTokenType = 3;
constexpr int32_t kUserDefinedTokenType = 4;
constexpr char kCtxMarker[] = "\xEE\xB8\x82";   // U+EE02
constexpr char kInMarker[] = "\xEE\xB8\x80";    // U+EE00
constexpr char kOutMarker[] = "\xEE\xB8\x81";   // U+EE01
constexpr char kProfMarker[] = "\xEE\xB8\x83";  // U+EE03

// The kanakanji-edge-33m layout: ordinary tokens, then U+EE02 / U+EE00 / U+EE01 as CONTROL.
azookey::host::ZenzaiTokenizerMetadata EdgeLikeTokenizerMetadata() {
  azookey::host::ZenzaiTokenizerMetadata metadata;
  metadata.vocabulary = {"<s>", "</s>", "ア", "日本", kCtxMarker, kInMarker, kOutMarker};
  metadata.token_types = {kControlTokenType, kControlTokenType, kNormalTokenType, kNormalTokenType,
                          kControlTokenType, kControlTokenType, kControlTokenType};
  return metadata;
}
}  // namespace

TEST(InferenceEngineTest, InfersPromptFormatFromControlTokens) {
  using azookey::host::InferZenzaiPromptFormat;
  using azookey::host::ZenzaiPromptFormat;

  EXPECT_EQ(InferZenzaiPromptFormat(EdgeLikeTokenizerMetadata()),
            ZenzaiPromptFormat::KanakanjiEdgeV1);

  // zenz: the markers have no tokens of their own and go through byte-level BPE.
  azookey::host::ZenzaiTokenizerMetadata zenz;
  zenz.vocabulary = {"<s>", "</s>", "ア", "日本"};
  zenz.token_types = {kControlTokenType, kControlTokenType, kNormalTokenType, kNormalTokenType};
  EXPECT_EQ(InferZenzaiPromptFormat(zenz), ZenzaiPromptFormat::ZenzV3);
  EXPECT_EQ(InferZenzaiPromptFormat({}), ZenzaiPromptFormat::ZenzV3);

  // A vocabulary that also knows [PROF] was trained with instruction profiles.
  auto with_profile = EdgeLikeTokenizerMetadata();
  with_profile.vocabulary.push_back(kProfMarker);
  with_profile.token_types.push_back(kControlTokenType);
  EXPECT_EQ(InferZenzaiPromptFormat(with_profile), ZenzaiPromptFormat::ZenzV3);

  // Every marker must be a CONTROL token; a user-defined one is tokenized as text.
  auto user_defined = EdgeLikeTokenizerMetadata();
  user_defined.token_types[5] = kUserDefinedTokenType;
  EXPECT_EQ(InferZenzaiPromptFormat(user_defined), ZenzaiPromptFormat::ZenzV3);

  auto missing_marker = EdgeLikeTokenizerMetadata();
  missing_marker.vocabulary[6] = "語";
  EXPECT_EQ(InferZenzaiPromptFormat(missing_marker), ZenzaiPromptFormat::ZenzV3);

  auto without_types = EdgeLikeTokenizerMetadata();
  without_types.token_types.clear();
  EXPECT_EQ(InferZenzaiPromptFormat(without_types), ZenzaiPromptFormat::ZenzV3);
}

TEST(InferenceEngineTest, BuildsPromptInEachFormat) {
  using azookey::host::BuildZenzaiPrompt;
  using azookey::host::ZenzaiPromptFormat;
  const auto in_out = std::string(kInMarker) + "ニホンゴ" + kOutMarker;

  azookey::core::ConversionContext no_context;
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", no_context, ZenzaiPromptFormat::ZenzV3), in_out);
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", no_context, ZenzaiPromptFormat::KanakanjiEdgeV1),
            std::string(kCtxMarker) + in_out);

  azookey::core::ConversionContext with_context;
  with_context.preceding_text = "私は";
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", with_context, ZenzaiPromptFormat::ZenzV3),
            std::string(kCtxMarker) + "私は" + in_out);
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", with_context, ZenzaiPromptFormat::KanakanjiEdgeV1),
            std::string(kCtxMarker) + "私は" + in_out);

  // Only zenz-v3 carries the instruction profile.
  azookey::core::ConversionContext with_profile = with_context;
  with_profile.instruction_profile = "整える";
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", with_profile, ZenzaiPromptFormat::ZenzV3),
            std::string(kProfMarker) + "整える" + kCtxMarker + "私は" + in_out);
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", with_profile, ZenzaiPromptFormat::KanakanjiEdgeV1),
            std::string(kCtxMarker) + "私は" + in_out);
}

TEST(InferenceEngineTest, PromptDropsControlMarkersFromUserText) {
  using azookey::host::BuildZenzaiPrompt;
  using azookey::host::ContainsZenzaiControlMarker;
  using azookey::host::ZenzaiPromptFormat;
  const std::string markers = std::string("\xEE\xB8\x80") + "\xEE\xB8\x81" + "\xEE\xB8\x82" +
                              "\xEE\xB8\x83" + "\xEE\xBB\xBF";
  azookey::core::ConversionContext context;
  context.preceding_text = "私" + markers + "は";
  context.instruction_profile = markers + "整える";
  const auto kana = markers + "にほんご";

  for (const auto format : {ZenzaiPromptFormat::ZenzV3, ZenzaiPromptFormat::KanakanjiEdgeV1}) {
    azookey::core::ConversionContext clean = context;
    clean.preceding_text = "私は";
    clean.instruction_profile = "整える";
    const auto prompt = BuildZenzaiPrompt(kana, context, format);
    EXPECT_EQ(prompt, BuildZenzaiPrompt("にほんご", clean, format));
    // Only the separators the builder itself writes remain.
    const auto expected_markers = format == ZenzaiPromptFormat::ZenzV3 ? 4 : 3;
    int count = 0;
    for (size_t i = 0; i + 2 < prompt.size(); ++i) {
      if (ContainsZenzaiControlMarker(prompt.substr(i, 3))) ++count;
    }
    EXPECT_EQ(count, expected_markers);
  }

  // A profile made only of markers is empty once they are dropped, so no empty [PROF] is written.
  azookey::core::ConversionContext marker_only_profile;
  marker_only_profile.instruction_profile = markers;
  EXPECT_EQ(BuildZenzaiPrompt("にほんご", marker_only_profile, ZenzaiPromptFormat::ZenzV3),
            BuildZenzaiPrompt("にほんご", azookey::core::ConversionContext{},
                              ZenzaiPromptFormat::ZenzV3));

  // The 30 characters are counted after the markers are dropped.
  azookey::core::ConversionContext long_context;
  long_context.preceding_text = "b" + markers + std::string(29, 'a');
  azookey::core::ConversionContext plain;
  plain.preceding_text = "b" + std::string(29, 'a');
  EXPECT_EQ(BuildZenzaiPrompt("あ", long_context, ZenzaiPromptFormat::ZenzV3),
            BuildZenzaiPrompt("あ", plain, ZenzaiPromptFormat::ZenzV3));
}

TEST(InferenceEngineTest, BeamTokenChoicesSkipExcludedControlTokens) {
  using azookey::host::SelectZenzaiTokenChoices;
  // Token 1 has the highest logit but is a control token that does not end generation.
  const std::vector<float> logits{1.0f, 5.0f, 3.0f, 4.0f, 2.0f};
  const std::vector<uint8_t> excluded{0, 1, 0, 0, 0};

  const auto choices = SelectZenzaiTokenChoices(logits, excluded, 2);
  ASSERT_EQ(choices.size(), 2u);
  EXPECT_EQ(choices[0].token, 3);
  EXPECT_EQ(choices[1].token, 2);
  // The excluded token still counts in the softmax denominator.
  double denom = 0.0;
  for (const auto logit : logits) denom += std::exp(static_cast<double>(logit) - 5.0);
  const double log_denom = 5.0 + std::log(denom);
  EXPECT_DOUBLE_EQ(choices[0].logprob, 4.0 - log_denom);
  EXPECT_DOUBLE_EQ(choices[1].logprob, 3.0 - log_denom);

  // Without exclusions the order is the plain top-k.
  const auto unfiltered = SelectZenzaiTokenChoices(logits, {}, 3);
  ASSERT_EQ(unfiltered.size(), 3u);
  EXPECT_EQ(unfiltered[0].token, 1);
  EXPECT_EQ(unfiltered[1].token, 3);
  EXPECT_EQ(unfiltered[2].token, 2);
  EXPECT_DOUBLE_EQ(unfiltered[0].logprob, 5.0 - log_denom);

  EXPECT_TRUE(SelectZenzaiTokenChoices(logits, excluded, 0).empty());
  EXPECT_TRUE(SelectZenzaiTokenChoices({}, {}, 2).empty());
}

TEST(InferenceEngineTest, LocalAiIsDisabledForPromptFormatWithoutProfile) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_prompt_format_ai.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  const std::string model_path = TempPath("azookey_prompt_format_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  const auto transform = [&](std::optional<azookey::host::ZenzaiPromptFormat> format) {
    auto engine = MakeEngine(store);
    azookey::host::ModelLoadOptions options;
    options.path = model_path;
    options.backend = azookey::host::BackendKind::Cpu;
    options.prompt_format = format;
    EnableMockZenzaiCandidatesForTests(options);
    EXPECT_TRUE(engine->LoadModelWithResult(options).ok);
    EXPECT_TRUE(engine->model_loaded());
    azookey::host::AiTransformRequest request;
    request.task = azookey::host::AiTask::Cleanup;
    request.text = "にほんご";
    request.raw_romaji = "nihongo";
    return engine->TransformLocal(request, nullptr,
                                  std::chrono::steady_clock::now() + std::chrono::seconds(30));
  };

  const auto edge = transform(azookey::host::ZenzaiPromptFormat::KanakanjiEdgeV1);
  EXPECT_FALSE(edge.ok);
  EXPECT_EQ(edge.error_class, azookey::host::AiErrorClass::Disabled);

  // zenz-v3, declared or inferred, still runs the local task.
  for (const auto format : {std::optional<azookey::host::ZenzaiPromptFormat>{},
                            std::optional(azookey::host::ZenzaiPromptFormat::ZenzV3)}) {
    const auto zenz = transform(format);
    EXPECT_TRUE(zenz.ok) << static_cast<int>(zenz.error_class);
    EXPECT_EQ(zenz.result, "日本語");
  }

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadModelLoadsValidGgufWithCpuBackend) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_load_valid.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_minimal_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(options);

  const auto result = engine->LoadModelWithResult(options);
  EXPECT_TRUE(result.ok);
  EXPECT_FALSE(result.error.has_value());
  EXPECT_TRUE(engine->model_loaded());
  EXPECT_FALSE(engine->last_error().has_value());

  auto cands = engine->QueryCandidates("にほんご", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "日本語");
  EXPECT_EQ(cands.front().source, azookey::core::CandidateSource::Model);
  EXPECT_NE(cands.front().debug_info.find("zenzai;lp="), std::string::npos);
  EXPECT_NE(cands.front().debug_info.find(";avg="), std::string::npos);
  EXPECT_NE(std::find_if(cands.begin(), cands.end(),
                         [](const auto& candidate) {
                           return candidate.surface == "日本語入力" &&
                                  candidate.source == azookey::core::CandidateSource::Model;
                         }),
            cands.end());
  EXPECT_FALSE(engine->effective_last_error().has_value());

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, PrivateUseAndControlMarkerClassification) {
  using azookey::host::ContainsPrivateUseCodepoint;
  using azookey::host::ContainsZenzaiControlMarker;
  // U+EE01 / U+EE08 are prompt control markers; U+E000, U+F8FF and U+E5CE are other Private Use.
  EXPECT_TRUE(ContainsZenzaiControlMarker("京\xEE\xB8\x81京"));
  EXPECT_TRUE(ContainsZenzaiControlMarker("\xEE\xB8\x80"));   // U+EE00
  EXPECT_TRUE(ContainsZenzaiControlMarker("\xEE\xBB\xBF"));   // U+EEFF
  EXPECT_FALSE(ContainsZenzaiControlMarker("\xEE\xBC\x80"));  // U+EF00
  EXPECT_FALSE(ContainsZenzaiControlMarker("\xEE\xB7\xBF"));  // U+EDFF
  EXPECT_TRUE(ContainsPrivateUseCodepoint("\xEE\x80\x80"));   // U+E000
  EXPECT_TRUE(ContainsPrivateUseCodepoint("\xEF\xA3\xBF"));   // U+F8FF
  EXPECT_TRUE(ContainsPrivateUseCodepoint("\xEE\x97\x8E"));   // U+E5CE
  EXPECT_FALSE(
      ContainsPrivateUseCodepoint("\xEF\xA4\x80"));  // U+F900, a CJK compatibility ideograph
  EXPECT_FALSE(ContainsPrivateUseCodepoint("\xEE\x7F\x80"));  // not valid UTF-8: no match
  EXPECT_FALSE(ContainsPrivateUseCodepoint("日本語 apple 😀"));
  EXPECT_FALSE(ContainsPrivateUseCodepoint(""));
  // A cut-off character is not a code point yet: scanning stops without a match.
  EXPECT_FALSE(ContainsPrivateUseCodepoint("日\xEE\xB8"));
}

TEST(InferenceEngineTest, DropPrivateUseCandidatesKeepsOrderAndTheRest) {
  std::vector<azookey::core::Candidate> candidates;
  for (const char* surface : {"京\xEE\xB8\x81京", "正常", "\xEE\x80\x80", "次点", "Apple"}) {
    azookey::core::Candidate candidate;
    candidate.surface = surface;
    candidates.push_back(std::move(candidate));
  }
  azookey::host::DropPrivateUseCandidates(candidates);
  ASSERT_EQ(candidates.size(), 3u);
  EXPECT_EQ(candidates[0].surface, "正常");
  EXPECT_EQ(candidates[1].surface, "次点");
  EXPECT_EQ(candidates[2].surface, "Apple");
}

TEST(InferenceEngineTest, DropMixedKanaAsciiModelCandidatesOnlyForAnAsciiReading) {
  using azookey::core::Candidate;
  using azookey::core::CandidateSource;
  const auto make = [](const char* surface, CandidateSource source) {
    Candidate candidate;
    candidate.surface = surface;
    candidate.source = source;
    return candidate;
  };
  const auto surfaces_of = [](const std::vector<Candidate>& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& candidate : candidates) surfaces.push_back(candidate.surface);
    return surfaces;
  };
  const std::vector<Candidate> input{
      make("あっpエ", CandidateSource::Model),     make("アッpえ", CandidateSource::Model),
      make("Apple", CandidateSource::Model),       make("あっぷる", CandidateSource::Model),
      make("林檎apple", CandidateSource::Model),   make("あっpエ", CandidateSource::UserDictionary),
      make("アッpえ", CandidateSource::Heuristic),
  };

  auto with_ascii = input;
  azookey::host::DropMixedKanaAsciiModelCandidates(with_ascii, "あっpぇ");
  // Kana-only, letters-only and kanji-with-letters model surfaces stay, and so does every
  // candidate of another source, even one that mixes the scripts.
  EXPECT_EQ(surfaces_of(with_ascii),
            (std::vector<std::string>{"Apple", "あっぷる", "林檎apple", "あっpエ", "アッpえ"}));

  auto without_ascii = input;
  azookey::host::DropMixedKanaAsciiModelCandidates(without_ascii, "あっぷる");
  EXPECT_EQ(surfaces_of(without_ascii), surfaces_of(input));
}

// M63-B (mixed-english-auto-conversion-spec section 7): the English segments M63
// put into the reading are not letters the kana table left behind.
TEST(InferenceEngineTest, DropMixedKanaAsciiModelCandidatesSkipsTheEnglishSegments) {
  using azookey::core::Candidate;
  using azookey::core::CandidateSource;
  const auto make = [](const char* surface) {
    Candidate candidate;
    candidate.surface = surface;
    candidate.source = CandidateSource::Model;
    return candidate;
  };
  const auto surfaces_of = [](const std::vector<Candidate>& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& candidate : candidates) surfaces.push_back(candidate.surface);
    return surfaces;
  };
  // きょうは|GitHub|に|push|した: the English segments are bytes 12-18 and 21-25.
  const std::string reading = "きょうはGitHubにpushした";
  const std::vector<Candidate> input{make("今日はGitHubにpushした"),
                                     make("今日はgithubにpushした")};
  auto skipped = input;
  azookey::host::DropMixedKanaAsciiModelCandidates(skipped, reading, {{12, 18}, {21, 25}});
  EXPECT_EQ(surfaces_of(skipped), surfaces_of(input));
  auto judged = input;
  azookey::host::DropMixedKanaAsciiModelCandidates(judged, reading);
  EXPECT_TRUE(judged.empty());

  // Letters left in a Japanese segment keep the rule, judged on the surface
  // without the English segments.
  std::vector<Candidate> leftover{make("GitHubを見て"), make("GitHubを見てk"),
                                  make("Githubを見て")};
  azookey::host::DropMixedKanaAsciiModelCandidates(leftover, "GitHubをみてk", {{0, 6}});
  EXPECT_EQ(surfaces_of(leftover), (std::vector<std::string>{"GitHubを見て"}));
}

TEST(InferenceEngineTest, DropRepeatedUnitModelCandidatesKeepsWhatTheReadingSupports) {
  using azookey::core::Candidate;
  using azookey::core::CandidateSource;
  const auto make = [](const char* surface, CandidateSource source = CandidateSource::Model) {
    Candidate candidate;
    candidate.surface = surface;
    candidate.source = source;
    return candidate;
  };
  const auto surfaces_of = [](const std::vector<Candidate>& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& candidate : candidates) surfaces.push_back(candidate.surface);
    return surfaces;
  };
  const auto filtered = [&](std::vector<Candidate> input, const char* reading) {
    azookey::host::DropRepeatedUnitModelCandidates(input, reading);
    return surfaces_of(input);
  };

  // A run the reading does not hold goes: symbols, emoji, a word and a single kanji, and the
  // order of the rest stays.
  EXPECT_EQ(filtered({make("New!!!!!!"), make("入力"), make("病院🏥🏥🏥"), make("製品保証・・・・"),
                      make("製製製"), make("明日明日明日"), make("ニュウリョク")},
                     "にゅうりょく"),
            (std::vector<std::string>{"入力", "ニュウリョク"}));
  // Ordinary candidates, a doubled word and a word with 々 are not repeats of three.
  EXPECT_EQ(
      filtered({make("県級"), make("研修"), make("黄疸"), make("明日明日"), make("明日明々"),
                make("人々"), make("あはは")},
               "あしたあした"),
      (std::vector<std::string>{"県級", "研修", "黄疸", "明日明日", "明日明々", "人々", "あはは"}));
  // The same run in the reading is kept, and hiragana in the reading match katakana.
  EXPECT_EQ(filtered({make("わははは!!!"), make("あああ"), make("プルルル"), make("ｗｗｗ")},
                     "わははは!!!ぷるるるＷＷＷあああ"),
            (std::vector<std::string>{"わははは!!!", "あああ", "プルルル", "ｗｗｗ"}));
  // Numbers with separators, an address and an emoji join sequence repeat legitimately.
  EXPECT_EQ(
      filtered({make("1,000,000,000"), make("192.0.0.0"), make("10:00:00:00"),
                make("👨\xE2\x80\x8D👨\xE2\x80\x8D👨\xE2\x80\x8D👦"), make(",,,,"), make("....")},
               "いちおく"),
      (std::vector<std::string>{"1,000,000,000", "192.0.0.0", "10:00:00:00",
                                "👨\xE2\x80\x8D👨\xE2\x80\x8D👨\xE2\x80\x8D👦"}));
  // Digits alone are a number, and text that is not valid UTF-8 is not judged.
  EXPECT_EQ(filtered({make("10000"), make("1000"), make("!!!!")}, "いちまん"),
            (std::vector<std::string>{"10000", "1000"}));
  EXPECT_EQ(filtered({make("!!!!\xEE\x7F")}, "かんたん"),
            (std::vector<std::string>{"!!!!\xEE\x7F"}));
  EXPECT_EQ(filtered({make("!!!!")}, "\xEE\x7F"), (std::vector<std::string>{"!!!!"}));
  // Candidates of another source are not judged.
  EXPECT_EQ(filtered({make("!!!!", CandidateSource::UserDictionary),
                      make("製製製", CandidateSource::SystemDictionary), make("!!!!")},
                     "かんたん"),
            (std::vector<std::string>{"!!!!", "製製製"}));
}

TEST(InferenceEngineTest, ZenzaiBlendOfKanaAndLettersIsDroppedForAnAsciiReadingOnly) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_mixed_script.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_mixed_script_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  const auto model_surfaces = [&](const std::string& reading) {
    std::vector<std::string> surfaces;
    for (const auto& candidate :
         engine->QueryCandidates(reading, "", kNowBase, nullptr, 10, false)) {
      if (candidate.source == azookey::core::CandidateSource::Model)
        surfaces.push_back(candidate.surface);
    }
    std::sort(surfaces.begin(), surfaces.end());
    return surfaces;
  };
  // The reading keeps a raw `p`: the two blends go, whether or not English candidates are on.
  EXPECT_EQ(model_surfaces("あっpぇ"), (std::vector<std::string>{"Apple", "あっぷる"}));
  // Without ASCII in the reading nothing is dropped.
  EXPECT_EQ(model_surfaces("ごじゅう"), (std::vector<std::string>{"あpえ", "五十"}));

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, ExtendBeamSurfaceEndsTheBeamAtAControlMarker) {
  using azookey::host::ExtendBeamSurface;
  const auto plain = ExtendBeamSurface("京", "都");
  EXPECT_FALSE(plain.control_marker);
  EXPECT_EQ(plain.surface, "京都");

  // The whole marker in one piece: the parent is the finished surface.
  const auto whole = ExtendBeamSurface("京", "\xEE\xB8\x81");
  EXPECT_TRUE(whole.control_marker);
  EXPECT_EQ(whole.surface, "京");

  // A marker split across tokens leaves the parent inside a character; only the complete
  // characters before it are kept, so the finished surface is valid UTF-8.
  const auto split = ExtendBeamSurface("京\xEE\xB8", "\x81");
  EXPECT_TRUE(split.control_marker);
  EXPECT_EQ(split.surface, "京");

  // A marker first in the surface leaves nothing to finish.
  const auto first = ExtendBeamSurface("", "\xEE\xB8\x88");
  EXPECT_TRUE(first.control_marker);
  EXPECT_TRUE(first.surface.empty());

  // Private Use outside the control range does not end the beam.
  const auto other = ExtendBeamSurface("京", "\xEE\x80\x80");
  EXPECT_FALSE(other.control_marker);
}

TEST(InferenceEngineTest, ZenzaiConvertPreservesFullwidthUnderscoreAndAt) {
  // An unloaded runtime with a mock fallback exercises both routes in either build.
  ContextCapturingConverter fallback;
  azookey::host::ZenzaiModelConverter converter(azookey::host::ZenzaiLoadResult{}, &fallback);
  for (const std::string reading :
       {"＿", "＠", "ひ＿", "＿＠", "かん＿", "だい3かい：かん「ひ・＿＠"}) {
    SCOPED_TRACE(reading);
    const auto candidates = converter.Convert(reading, {});
    ASSERT_FALSE(candidates.empty());
    EXPECT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates.front().surface, reading);
    EXPECT_EQ(candidates.front().reading, reading);
    EXPECT_EQ(candidates.front().source, azookey::core::CandidateSource::Heuristic);
    EXPECT_FALSE(converter.last_error().has_value());
  }

  for (const std::string reading : {"ひ：", "ひ！", "ひー"}) {
    SCOPED_TRACE(reading);
    const auto candidates = converter.Convert(reading, {});
    ASSERT_FALSE(candidates.empty());
    EXPECT_EQ(candidates.front().surface, "候補1");
  }

  azookey::core::ConversionContext live;
  live.live = true;
  const auto live_candidates = converter.Convert("ひ＿", live);
  ASSERT_FALSE(live_candidates.empty());
  EXPECT_EQ(live_candidates.front().surface, "候補1");
}

TEST(InferenceEngineTest, ZenzaiConvertRejectsPrivateUseGenerationsDirectly) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = TempPath("azookey_private_use_convert.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ZenzaiRuntimeOptions runtime_options;
  runtime_options.mock_candidates_for_tests = true;
  auto loaded = azookey::host::LoadZenzaiGgufModel(model_path, runtime_options);
  ASSERT_TRUE(loaded.ok);
  azookey::host::ZenzaiModelConverter converter(std::move(loaded), nullptr);

  // The mock generates five surfaces: a complete one with U+EE01 inside, one with U+EE08 that was
  // cut off, one whose safe prefix is U+EE01, and two clean ones. Only the clean ones remain, and
  // the converter alone (no engine filter) has to be the one dropping the rest.
  const auto candidates = converter.Convert("ふくすう", {});
  std::vector<std::string> surfaces;
  for (const auto& candidate : candidates) {
    surfaces.push_back(candidate.surface);
    EXPECT_EQ(candidate.source, azookey::core::CandidateSource::Model);
    ASSERT_TRUE(candidate.rerank_signals.zenzai_avg_logprob.has_value());
    const bool partial = candidate.surface == "複数";
    EXPECT_DOUBLE_EQ(*candidate.rerank_signals.zenzai_avg_logprob, partial ? -0.25 : -1.0 / 3.0);
    EXPECT_EQ(candidate.rerank_signals.candidate_length, partial ? 2U : 3U);
    EXPECT_FALSE(candidate.rerank_signals.dictionary_score.has_value());
  }
  std::sort(surfaces.begin(), surfaces.end());
  EXPECT_EQ(surfaces, (std::vector<std::string>{"複数", "複数形"}));

  std::remove(model_path.c_str());
}

TEST(InferenceEngineTest, ZenzaiConvertLeavesTheFeatureMissingForNonFiniteLogprobs) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = TempPath("azookey_nonfinite_logprob_convert.gguf");
  WriteMinimalGguf(model_path);
  azookey::host::ZenzaiRuntimeOptions runtime_options;
  runtime_options.mock_candidates_for_tests = true;
  auto loaded = azookey::host::LoadZenzaiGgufModel(model_path, runtime_options);
  std::remove(model_path.c_str());
  ASSERT_TRUE(loaded.ok);
  azookey::host::ZenzaiModelConverter converter(std::move(loaded), nullptr);

  const auto candidates = converter.Convert("ひゆうげん", {});
  ASSERT_EQ(candidates.size(), 2U);
  for (const auto& candidate : candidates) {
    SCOPED_TRACE(candidate.surface);
    EXPECT_EQ(candidate.source, azookey::core::CandidateSource::Model);
    EXPECT_FALSE(candidate.rerank_signals.zenzai_avg_logprob.has_value());
  }
}

TEST(InferenceEngineTest, ZenzaiGenerationWithControlMarkersNeverReachesCandidates) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_private_use.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_private_use_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  // The mock generations hold U+EE01 / U+EE08 in three of five surfaces; the engine returns the
  // rest.
  const auto candidates = engine->QueryCandidates("ふくすう", "", kNowBase, nullptr, 10, false);
  ASSERT_FALSE(candidates.empty());
  for (const auto& candidate : candidates) {
    EXPECT_FALSE(azookey::host::ContainsPrivateUseCodepoint(candidate.surface))
        << candidate.surface;
  }
  const auto has_model_surface = [&](const std::string& surface) {
    return std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
      return candidate.surface == surface &&
             candidate.source == azookey::core::CandidateSource::Model;
    });
  };
  EXPECT_TRUE(has_model_surface("複数"));
  EXPECT_TRUE(has_model_surface("複数形"));

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTraceTest, ModelExceptionAndFallbackProduceOneInferenceSample) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const auto model_path = TempPath("azookey_trace_exception_fallback.gguf");
  const auto log_path = TempPath("azookey_trace_exception_fallback.jsonl");
  std::remove(model_path.c_str());
  std::remove(log_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::InferenceEngine engine(std::make_unique<ThrowOnceConverter>(), nullptr, {},
                                        &logger);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine.LoadModelWithResult(options).ok);

  const azookey::host::InferenceTelemetry telemetry{42, {}, "018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e2"};
  const auto candidates =
      engine.QueryCandidates("にほん", "", kNowBase, nullptr, 10, false, &telemetry);
  ASSERT_FALSE(candidates.empty());

  std::ifstream stream(log_path);
  int inference_samples = 0;
  for (std::string line; std::getline(stream, line);) {
    if (line.find("\"phase\":\"model_inference\"") == std::string::npos) continue;
    ++inference_samples;
    EXPECT_NE(line.find("\"result\":\"ok\""), std::string::npos);
    EXPECT_NE(line.find("\"backend\":\"cpu\""), std::string::npos);
    EXPECT_EQ(line.find("\"engine\""), std::string::npos);
  }
  EXPECT_EQ(inference_samples, 1);
  std::remove(model_path.c_str());
  std::remove(log_path.c_str());
}

TEST(InferenceEngineTraceTest, RerankerCancellationLogsCancelledPhase) {
  const auto log_path = TempPath("azookey_host_rerank_cancel.jsonl");
  std::remove(log_path.c_str());
  std::atomic<bool> cancel{false};
  CancelOnScoreLearningStore store(cancel);
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store,
                                        {}, &logger);
  const azookey::host::InferenceTelemetry telemetry{42, {}, "018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e2"};

  const auto candidates =
      engine.QueryCandidates("にほん", "", kNowBase, &cancel, 10, false, &telemetry);
  EXPECT_TRUE(cancel.load(std::memory_order_relaxed));
  EXPECT_TRUE(candidates.empty());

  std::ifstream stream(log_path);
  ASSERT_TRUE(stream.is_open());
  int rerank_samples = 0;
  for (std::string line; std::getline(stream, line);) {
    if (line.find("\"phase\":\"rerank\"") == std::string::npos) continue;
    ++rerank_samples;
    EXPECT_NE(line.find("\"result\":\"cancelled\""), std::string::npos);
  }
  EXPECT_EQ(rerank_samples, 1);
  std::remove(log_path.c_str());
}

TEST(InferenceEngineTest, LoadedZenzaiRuntimeWithoutMockCandidatesFallsBackOnly) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_no_mock.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_no_mock_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cpu;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  auto cands = engine->QueryCandidates("にほんご", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "にほんご");
  EXPECT_NE(cands.front().debug_info.find("zenzai-degraded"), std::string::npos);
  EXPECT_TRUE(std::none_of(cands.begin(), cands.end(), [](const auto& candidate) {
    return candidate.source == azookey::core::CandidateSource::Model;
  }));
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_NE(engine->effective_last_error()->find("empty-generation"), std::string::npos);
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadedZenzaiRuntimeDegradesToFallbackAndRecovers) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_degraded.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_degraded_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  ASSERT_TRUE(engine->model_loaded());

  auto degraded = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(degraded.empty());
  EXPECT_NE(degraded.front().debug_info.find("zenzai-degraded"), std::string::npos);
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_NE(engine->effective_last_error()->find("empty-generation"), std::string::npos);
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  auto nll_config = engine->config();
  nll_config.nll.enabled = true;
  engine->ApplyConfig(nll_config);
  const auto nll_degraded = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_EQ(nll_degraded.size(), degraded.size());
  for (size_t i = 0; i < degraded.size(); ++i) {
    EXPECT_EQ(nll_degraded[i].surface, degraded[i].surface);
    EXPECT_EQ(nll_degraded[i].score, degraded[i].score);
    EXPECT_EQ(nll_degraded[i].debug_info, degraded[i].debug_info);
  }
  // NLL must not replace the conversion failure with its own inference error.
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_NE(engine->effective_last_error()->find("empty-generation"), std::string::npos);
  nll_config.nll.enabled = false;
  engine->ApplyConfig(nll_config);

  auto recovered = engine->QueryCandidates("にほんご", "", kNowBase);
  ASSERT_FALSE(recovered.empty());
  EXPECT_EQ(recovered.front().surface, "日本語");
  EXPECT_FALSE(engine->effective_last_error().has_value());
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  // A mock runtime is loaded in the no-llama build, but cannot score NLL.
  // Repeated NLL requests must neither contaminate health nor change candidates.
  azookey::host::ZenzaiRuntimeOptions runtime_options;
  runtime_options.mock_candidates_for_tests = true;
  auto loaded = azookey::host::LoadZenzaiGgufModel(model_path, runtime_options);
  ASSERT_TRUE(loaded.ok);
  azookey::host::ZenzaiModelConverter scorer(std::move(loaded), nullptr);
  ASSERT_TRUE(scorer.runtime_loaded());
  std::vector<azookey::core::Candidate> targets(1);
  targets.front().surface = "日本語";
  targets.front().source = azookey::core::CandidateSource::SystemDictionary;
  targets.front().score = 1.0;
  nll_config.nll.enabled = true;
  engine->ApplyConfig(nll_config);
  for (int request = 0; request < 4; ++request) {
    EXPECT_EQ(scorer.RerankNll("にほんご", targets, {}, nll_config.nll).reason, "model_not_loaded");
    EXPECT_FALSE(scorer.last_error().has_value());
    EXPECT_DOUBLE_EQ(targets.front().score, 1.0);
    EXPECT_TRUE(targets.front().debug_info.empty());
    const auto unchanged = engine->QueryCandidates("にほんご", "", kNowBase);
    ASSERT_EQ(unchanged.size(), recovered.size());
    for (size_t i = 0; i < recovered.size(); ++i) {
      EXPECT_EQ(unchanged[i].surface, recovered[i].surface);
      EXPECT_EQ(unchanged[i].score, recovered[i].score);
      EXPECT_EQ(unchanged[i].debug_info, recovered[i].debug_info);
    }
    EXPECT_FALSE(engine->effective_last_error().has_value());
  }

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

namespace {
// Answers every reading with the same ranked list, as a model that produced
// broken generations above a usable one would.
class ScriptedConverter final : public azookey::core::IConverter {
 public:
  explicit ScriptedConverter(std::vector<azookey::core::Candidate> candidates,
                             bool script_all_routes = false)
      : candidates_(std::move(candidates)), script_all_routes_(script_all_routes) {}
  std::vector<azookey::core::Candidate> Convert(const std::string&,
                                                const azookey::core::ConversionContext&) override {
    return candidates_;
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string&, const azookey::core::ConversionContext&) override {
    return script_all_routes_ ? candidates_ : std::vector<azookey::core::Candidate>{};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return script_all_routes_ ? candidates_ : std::vector<azookey::core::Candidate>{};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

 private:
  std::vector<azookey::core::Candidate> candidates_;
  bool script_all_routes_{};
};

// Records the instruction profile of every context it converts.
class ProfileRecordingConverter final : public azookey::core::IConverter {
 public:
  explicit ProfileRecordingConverter(std::vector<std::string>* profiles) : profiles_(profiles) {}
  std::vector<azookey::core::Candidate> Convert(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    profiles_->push_back(context.instruction_profile);
    return {{"日本", kana, 1.0, azookey::core::CandidateSource::SystemDictionary, "dict"}};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string&, const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

 private:
  std::vector<std::string>* profiles_;
};
}  // namespace

// conversion-quality-benchmark-spec section 15.5: the bench-only profile reaches the contexts of
// the conversion and of NLL rerank, and requests carry no profile unless the bench sets one.
TEST(InferenceEngineTest, BenchInstructionProfileReachesConversionAndNllContexts) {
  std::vector<std::string> converted;
  std::vector<std::string> scored;
  azookey::host::EngineConfig config;
  config.nll.enabled = true;
  azookey::host::InferenceEngine engine(std::make_unique<ProfileRecordingConverter>(&converted),
                                        nullptr, config);
  engine.SetNllContextObserverForTests([&scored](const azookey::core::ConversionContext& context) {
    scored.push_back(context.instruction_profile);
  });
  const auto all_equal = [](const std::vector<std::string>& values, const std::string& expected) {
    return !values.empty() && std::all_of(values.begin(), values.end(),
                                          [&](const std::string& v) { return v == expected; });
  };

  (void)engine.QueryCandidates("にほん", "", kNowBase);
  EXPECT_TRUE(all_equal(converted, ""));
  EXPECT_TRUE(all_equal(scored, ""));

  const std::string profile = "日本語の文章";
  engine.SetBenchInstructionProfile(profile);
  converted.clear();
  scored.clear();
  (void)engine.QueryCandidates("にほん", "", kNowBase);
  EXPECT_TRUE(all_equal(converted, profile));
  EXPECT_TRUE(all_equal(scored, profile));
}

TEST(InferenceEngineTest, TinyRerankerObserverSeesMergedFeaturesWithoutChangingRanking) {
  using azookey::core::Candidate;
  using azookey::core::CandidateSource;
  for (const std::string_view path : {"normal", "live", "mixed"}) {
    SCOPED_TRACE(path);
    const bool live = path == "live";
    const bool mixed = path == "mixed";
    const std::string reading = mixed ? "PCをみる" : "にほん";
    Candidate model_word{"日本", reading, 0.875, CandidateSource::Model, "model"};
    model_word.rerank_signals.zenzai_avg_logprob = -1.25;
    Candidate dictionary_word{"変換候補", reading, 0.25, CandidateSource::SystemDictionary, "dict"};
    dictionary_word.rerank_signals.dictionary_score = dictionary_word.score;
    Candidate model_duplicate{"変換候補", reading, 0.75, CandidateSource::Model, "model"};
    model_duplicate.rerank_signals.zenzai_avg_logprob = -2.0;
    Candidate heuristic{"補助", reading, 0.5, CandidateSource::Heuristic, "heuristic"};

    ScopedTempDirectory temp;
    azookey::learning::UserDictionary dictionary(temp.File("user.json"),
                                                 &azookey::learning::test::Crypto());
    ASSERT_TRUE(dictionary.Load());
    azookey::host::EngineConfig config;
    config.nll.enabled = true;
    config.lattice.enabled = false;
    azookey::host::InferenceEngine engine(
        std::make_unique<ScriptedConverter>(
            std::vector<Candidate>{model_word, dictionary_word, model_duplicate, heuristic}),
        nullptr, config);
    engine.SetUserDictionary(&dictionary);
    azookey::learning::UserWord word{"日本", reading};
    word.value = 0.625;
    ASSERT_TRUE(engine.AddUserWord(word));

    bool saw_nll_context = false;
    engine.SetNllContextObserverForTests(
        [&](const azookey::core::ConversionContext&) { saw_nll_context = true; });
    azookey::host::MixedConversionOptions mixed_options;
    mixed_options.english_ranges = {{0, 2}};
    const auto query = [&]() -> std::vector<Candidate> {
      if (live) {
        const auto candidate = engine.QueryLiveConversion(reading, "", kNowBase, nullptr);
        if (candidate) return {*candidate};
        return {};
      }
      return engine
          .QueryCandidatesEx(reading, "", kNowBase, nullptr, 0, false, nullptr, nullptr,
                             mixed ? &mixed_options : nullptr)
          .candidates;
    };
    const auto baseline = query();
    ASSERT_EQ(baseline.size(), live ? 1U : 3U);
    saw_nll_context = false;

    size_t observations = 0;
    engine.SetTinyRerankerFeatureObserverForTests([&](auto candidates, auto features) {
      ++observations;
      EXPECT_EQ(saw_nll_context, !live);
      ASSERT_EQ(candidates.size(), 3U);
      ASSERT_EQ(features.size(), candidates.size());
      EXPECT_EQ(candidates[0].surface, "日本");
      EXPECT_EQ(candidates[0].source, CandidateSource::UserDictionary);
      EXPECT_EQ(features[0], (std::array<float, 12>{-1.25f, 0.625f, 0, 0, 0, 0, 2, 1, 0, 1, 0, 0}));
      EXPECT_EQ(candidates[1].surface, "変換候補");
      EXPECT_EQ(candidates[1].source, CandidateSource::Model);
      EXPECT_EQ(features[1], (std::array<float, 12>{-2.0f, 0.25f, 0, 0, 0, 0, 4, 1, 0, 0, 0, 0}));
      EXPECT_EQ(candidates[2].surface, "補助");
      EXPECT_EQ(features[2], (std::array<float, 12>{-10.0f, 0, 0, 0, 0, 0, 2, 1, 0, 0, 0, 0}));
    });
    const auto observed = query();
    EXPECT_EQ(observations, 1U);
    ASSERT_EQ(observed.size(), baseline.size());
    for (size_t i = 0; i < observed.size(); ++i) {
      EXPECT_EQ(observed[i].surface, baseline[i].surface);
      EXPECT_EQ(observed[i].score, baseline[i].score);
    }
  }
}

TEST(InferenceEngineTest, TinyRerankerCoversEveryRouteAndOffPreservesOrderAndScores) {
  using azookey::core::Candidate;
  using azookey::reranker::test::MockTinyRerankerRuntime;
  using namespace std::chrono_literals;
  ScopedTempDirectory temp;
  const auto model = azookey::core::Utf8Path(temp.File("tiny.onnx"));
  std::ofstream(model).put('x');
  azookey::learning::UserDictionary dictionary(temp.File("user.json"),
                                               &azookey::learning::test::Crypto());
  ASSERT_TRUE(dictionary.Load());
  Candidate high{"上", "かな", 1.0625};
  Candidate low{"下位", "かな", 1.0};
  low.rerank_signals.dictionary_score = 0.5;
  azookey::host::EngineConfig cfg;
  cfg.lattice.enabled = false;
  azookey::host::InferenceEngine engine(
      std::make_unique<ScriptedConverter>(std::vector<Candidate>{high, low}, true), nullptr, cfg);
  engine.SetUserDictionary(&dictionary);
  ASSERT_TRUE(engine.AddUserWord({"予測", "かなよみ"}));
  auto calls = std::make_shared<std::atomic<int>>(0);
  auto mock = std::make_shared<MockTinyRerankerRuntime>([calls](auto features, const auto&) {
    ++*calls;
    std::vector<float> scores;
    for (const auto& row : features) scores.push_back(row[1] == 0.5f ? 1.0f : 0.0f);
    return scores;
  });
  int loads = 0;
  engine.SetTinyRerankerRuntimeFactoryForTests(
      [&](const auto&) {
        ++loads;
        return mock;
      },
      2s);
  cfg.tiny_reranker.model_path = azookey::core::PathToUtf8(model);
  azookey::host::MixedConversionOptions mixed;
  mixed.english_ranges = {{0, 2}};
  mixed.typo_correction = false;

  struct Route {
    const char* name;
    std::function<std::vector<Candidate>()> query;
    int forwards;
  };
  const Route routes[]{
      {"conversion", [&] { return engine.QueryCandidates("かな", "", kNowBase); }, 1},
      {"live",
       [&] {
         const auto candidate = engine.QueryLiveConversion("かな", "", kNowBase, nullptr);
         return candidate ? std::vector<Candidate>{*candidate} : std::vector<Candidate>{};
       },
       1},
      {"mixed",
       [&] {
         return engine
             .QueryCandidatesEx("PCかな", "", kNowBase, nullptr, 0, false, nullptr, nullptr, &mixed)
             .candidates;
       },
       1},
      {"predictions", [&] { return engine.QueryPredictions("かな", "", kNowBase); }, 2},
      {"corrections", [&] { return engine.QueryCorrections("かな", "", "誤り", kNowBase); }, 1},
  };
  int expected_forwards = 0;
  int expected_loads = 0;
  for (const auto& route : routes) {
    SCOPED_TRACE(route.name);
    cfg.tiny_reranker.enabled = false;
    engine.ApplyConfig(cfg);
    const auto baseline = route.query();
    ASSERT_FALSE(baseline.empty());
    EXPECT_EQ(baseline.front().surface, "上");
    EXPECT_DOUBLE_EQ(baseline.front().score, high.score);
    EXPECT_EQ(calls->load(), expected_forwards);
    EXPECT_EQ(loads, expected_loads);

    cfg.tiny_reranker.enabled = true;
    engine.ApplyConfig(cfg);
    ASSERT_TRUE(engine.WaitForTinyRerankerLoad(10s));
    const auto reranked = route.query();
    ASSERT_FALSE(reranked.empty());
    EXPECT_EQ(reranked.front().surface, "下位");
    EXPECT_DOUBLE_EQ(reranked.front().score, 1.15);
    expected_forwards += route.forwards;
    ++expected_loads;
    EXPECT_EQ(calls->load(), expected_forwards);
    EXPECT_EQ(loads, expected_loads);

    cfg.tiny_reranker.enabled = false;
    engine.ApplyConfig(cfg);
    const auto disabled = route.query();
    ASSERT_EQ(disabled.size(), baseline.size());
    for (size_t i = 0; i < baseline.size(); ++i) {
      EXPECT_EQ(disabled[i].surface, baseline[i].surface);
      EXPECT_DOUBLE_EQ(disabled[i].score, baseline[i].score);
    }
    EXPECT_EQ(calls->load(), expected_forwards);
    EXPECT_EQ(loads, expected_loads);
  }
}

TEST(InferenceEngineTest, TinyRerankerReceivesLearnedUserSignalsOnEveryRoute) {
  using azookey::core::Candidate;
  using azookey::reranker::test::MockTinyRerankerRuntime;
  using namespace std::chrono_literals;
  ScopedTempDirectory temp;
  const auto model = azookey::core::Utf8Path(temp.File("tiny.onnx"));
  std::ofstream(model).put('x');
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::host::EngineConfig cfg;
  cfg.lattice.enabled = false;
  cfg.tiny_reranker.enabled = true;
  cfg.tiny_reranker.model_path = azookey::core::PathToUtf8(model);
  azookey::host::InferenceEngine engine(
      std::make_unique<ScriptedConverter>(
          std::vector<Candidate>{{"学習済", "かな", 1.0}, {"未学習", "かな", 0.5}}, true),
      &store, cfg);
  // One half-life after the only commit, so the recency is 0.5.
  ASSERT_TRUE(engine.CommitObservation("かな", "学習済", kNowBase - 30 * 86400));
  auto forward = std::make_shared<std::vector<std::array<float, 12>>>();
  engine.SetTinyRerankerRuntimeFactoryForTests(
      [forward](const auto&) {
        return std::make_shared<MockTinyRerankerRuntime>([forward](auto rows, const auto&) {
          forward->assign(rows.begin(), rows.end());
          return std::vector<float>(rows.size(), 0.0f);
        });
      },
      2s);
  ASSERT_TRUE(engine.WaitForTinyRerankerLoad(10s));

  const std::pair<const char*, std::function<void()>> routes[]{
      {"conversion", [&] { (void)engine.QueryCandidates("かな", "", kNowBase); }},
      {"predictions", [&] { (void)engine.QueryPredictions("かな", "", kNowBase); }},
      {"corrections", [&] { (void)engine.QueryCorrections("かな", "", "誤り", kNowBase); }},
  };
  for (const auto& [name, query] : routes) {
    SCOPED_TRACE(name);
    forward->clear();
    query();
    ASSERT_EQ(forward->size(), 2u);
    EXPECT_FLOAT_EQ((*forward)[0][2], std::log(2.0f));  // user_frequency
    EXPECT_NEAR((*forward)[0][3], 0.5f, 1e-5);          // recency_score
    EXPECT_EQ((*forward)[1][2], 0.0f);
    EXPECT_EQ((*forward)[1][3], 0.0f);
  }
}

TEST(InferenceEngineTest, TinyRerankerLoadFailureLogsItsCauseWithoutThePath) {
  using namespace std::chrono_literals;
  ScopedTempDirectory temp;
  const auto model = azookey::core::Utf8Path(temp.File("tiny.onnx"));
  std::ofstream(model).put('x');
  const auto log_path = temp.File("host.jsonl");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::EngineConfig cfg;
  cfg.tiny_reranker.enabled = true;
  cfg.tiny_reranker.model_path = azookey::core::PathToUtf8(model);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                        cfg, &logger);
  engine.SetTinyRerankerRuntimeFactoryForTests(
      [](const auto&) -> std::shared_ptr<azookey::reranker::ITinyRerankerRuntime> {
        throw azookey::reranker::TinyRerankerError("dll_not_found");
      });
  EXPECT_FALSE(engine.WaitForTinyRerankerLoad(10s));
  EXPECT_FALSE(engine.QueryCandidates("にほん", "", kNowBase).empty());

  std::ifstream stream(log_path);
  int samples = 0;
  for (std::string line; std::getline(stream, line);) {
    if (line.find("\"tiny_rerank\"") == std::string::npos) continue;
    ++samples;
    EXPECT_NE(line.find("\"tiny_used\":false"), std::string::npos) << line;
    EXPECT_NE(line.find("\"reason\":\"load_failed\""), std::string::npos) << line;
    EXPECT_NE(line.find("\"load_error\":\"dll_not_found\""), std::string::npos) << line;
    EXPECT_EQ(line.find("tiny.onnx"), std::string::npos) << line;
  }
  EXPECT_EQ(samples, 1);
}

TEST(InferenceEngineTest, TinyRerankerPredictionFailuresCountOnceAndKeepBothBatchesUnchanged) {
  using azookey::core::Candidate;
  using azookey::reranker::test::MockTinyRerankerRuntime;
  using namespace std::chrono_literals;
  ScopedTempDirectory temp;
  const auto model = azookey::core::Utf8Path(temp.File("tiny.onnx"));
  std::ofstream(model).put('x');
  azookey::learning::UserDictionary dictionary(temp.File("user.json"),
                                               &azookey::learning::test::Crypto());
  ASSERT_TRUE(dictionary.Load());
  azookey::host::EngineConfig cfg;
  cfg.lattice.enabled = false;
  cfg.tiny_reranker.model_path = azookey::core::PathToUtf8(model);
  cfg.tiny_reranker.failure_threshold = 2;
  azookey::host::InferenceEngine engine(
      std::make_unique<ScriptedConverter>(std::vector<Candidate>{{"予測", "かな", 0.6}}, true),
      nullptr, cfg);
  engine.SetUserDictionary(&dictionary);
  ASSERT_TRUE(engine.AddUserWord({"辞書", "かなよみ"}));
  const auto baseline = engine.QueryPredictions("かな", "", kNowBase);
  ASSERT_EQ(baseline.size(), 2u);
  cfg.tiny_reranker.enabled = true;
  engine.ApplyConfig(cfg);

  for (bool dictionary_fails : {true, false}) {
    SCOPED_TRACE(dictionary_fails ? "dictionary batch fails" : "model batch fails");
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto mock = std::make_shared<MockTinyRerankerRuntime>(
        [calls, dictionary_fails](auto rows, const auto&) {
          ++*calls;
          const bool dictionary_batch = rows.front()[9] == 1.0f;  // is_user_dict
          if (dictionary_batch == dictionary_fails) throw std::runtime_error("mock failure");
          return std::vector<float>(rows.size(), 1.0f);
        });
    engine.SetTinyRerankerRuntimeFactoryForTests([mock](const auto&) { return mock; }, 2s);
    ASSERT_TRUE(engine.WaitForTinyRerankerLoad(10s));
    const int calls_per_request = dictionary_fails ? 1 : 2;
    for (int request = 1; request <= 3; ++request) {
      const auto candidates = engine.QueryPredictions("かな", "", kNowBase);
      ASSERT_EQ(candidates.size(), baseline.size());
      for (size_t i = 0; i < baseline.size(); ++i) {
        EXPECT_EQ(candidates[i].surface, baseline[i].surface);
        EXPECT_DOUBLE_EQ(candidates[i].score, baseline[i].score);
      }
      // With a threshold of two requests, the third request cannot enter either batch.
      EXPECT_EQ(calls->load(), calls_per_request * (std::min)(request, 2));
    }
  }
}

// DEV-1648: live conversion takes the candidate window's final filters, and a
// dropped top candidate leaves the next one rather than the kana.
TEST(InferenceEngineTest, LiveConversionDropsPrivateUseAndMixedScriptGenerations) {
  using azookey::core::Candidate;
  using azookey::core::CandidateSource;
  const std::string private_use = "\xEE\xB8\x81";
  {
    azookey::host::InferenceEngine engine(
        std::make_unique<ScriptedConverter>(std::vector<Candidate>{
            {"京" + private_use + "京", "ふくすう", 2.0, CandidateSource::Model, "model"},
            {"複数", "ふくすう", 1.0, CandidateSource::Model, "model"}}),
        nullptr, {});
    const auto live = engine.QueryLiveConversion("ふくすう", "", kNowBase, nullptr);
    ASSERT_TRUE(live);
    EXPECT_EQ(live->surface, "複数");
  }
  {
    azookey::host::InferenceEngine engine(
        std::make_unique<ScriptedConverter>(
            std::vector<Candidate>{{"あっpエ", "あっpぇ", 2.0, CandidateSource::Model, "model"},
                                   {"あっぷる", "あっpぇ", 1.0, CandidateSource::Model, "model"}}),
        nullptr, {});
    const auto live = engine.QueryLiveConversion("あっpぇ", "", kNowBase, nullptr);
    ASSERT_TRUE(live);
    EXPECT_EQ(live->surface, "あっぷる");
  }
  {
    azookey::host::InferenceEngine engine(
        std::make_unique<ScriptedConverter>(std::vector<Candidate>{
            {"京" + private_use, "きょう", 2.0, CandidateSource::Model, "model"}}),
        nullptr, {});
    EXPECT_FALSE(engine.QueryLiveConversion("きょう", "", kNowBase, nullptr));
  }
}

TEST(InferenceEngineTest, LiveConversionDropsRepeatedUnitGenerations) {
  using azookey::core::Candidate;
  using azookey::core::CandidateSource;
  azookey::host::InferenceEngine engine(
      std::make_unique<ScriptedConverter>(std::vector<Candidate>{
          {"New!!!!!!", "にゅうりょく", 2.0, CandidateSource::Model, "model"},
          {"入力", "にゅうりょく", 1.0, CandidateSource::Model, "model"}}),
      nullptr, {});
  const auto live = engine.QueryLiveConversion("にゅうりょく", "", kNowBase, nullptr);
  ASSERT_TRUE(live);
  EXPECT_EQ(live->surface, "入力");
}

TEST(InferenceEngineTest, LiveZenzaiRequestsUseTopOneDecodeLimit) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_live_top_one.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_live_top_one_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  auto nbest = engine->QueryCandidates("にほんご", "", kNowBase, nullptr, 10, false);
  ASSERT_GE(nbest.size(), 2u);
  EXPECT_EQ(nbest.front().source, azookey::core::CandidateSource::Model);

  auto live = engine->QueryCandidates("にほんご", "", kNowBase + 1, nullptr, 10, true);
  ASSERT_EQ(live.size(), 1u);
  EXPECT_EQ(live.front().surface, "日本語");
  EXPECT_EQ(live.front().source, azookey::core::CandidateSource::Model);

  // DEV-1648: live conversion runs the same live beam as the per-key query.
  const auto live_conversion = engine->QueryLiveConversion("にほんご", "", kNowBase + 1, nullptr);
  ASSERT_TRUE(live_conversion);
  EXPECT_EQ(live_conversion->surface, "日本語");
  EXPECT_EQ(live_conversion->source, azookey::core::CandidateSource::Model);

  auto top_one = engine->QueryCandidates("にほんご", "", kNowBase + 2, nullptr, 1, false);
  ASSERT_EQ(top_one.size(), 1u);
  EXPECT_EQ(top_one.front().surface, "日本語");
  EXPECT_EQ(top_one.front().source, azookey::core::CandidateSource::Model);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, CanceledZenzaiConvertPreservesDegradedHealth) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_cancel_health.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_cancel_health_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  auto degraded = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(degraded.empty());
  ASSERT_TRUE(engine->effective_last_error().has_value());
  const auto degraded_error = *engine->effective_last_error();
  EXPECT_NE(degraded_error.find("empty-generation"), std::string::npos);

  std::atomic<bool> cancel{false};
  auto canceled = engine->QueryCandidates("きゃんせる", "", kNowBase + 1, &cancel);
  EXPECT_TRUE(cancel.load(std::memory_order_relaxed));
  EXPECT_TRUE(canceled.empty());
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_EQ(*engine->effective_last_error(), degraded_error);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadedZenzaiRuntimeRejectsInvalidUtf8Surface) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_invalid_utf8.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_invalid_utf8_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  ASSERT_TRUE(engine->model_loaded());

  auto degraded = engine->QueryCandidates("むこう", "", kNowBase);
  ASSERT_FALSE(degraded.empty());
  EXPECT_EQ(degraded.front().surface, "むこう");
  EXPECT_NE(degraded.front().debug_info.find("zenzai-degraded"), std::string::npos);
  EXPECT_NE(degraded.front().debug_info.find("invalid-utf8-surface"), std::string::npos);
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_NE(engine->effective_last_error()->find("invalid-utf8-surface"), std::string::npos);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, DeadlineBestSoFarTrimsOnlyIncompleteUtf8Suffix) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_deadline_utf8.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_deadline_utf8_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  ASSERT_TRUE(engine->model_loaded());

  auto candidates = engine->QueryCandidates("ちゅうだん", "", kNowBase);
  ASSERT_FALSE(candidates.empty());
  EXPECT_EQ(candidates.front().surface, "日本語");
  EXPECT_EQ(candidates.front().source, azookey::core::CandidateSource::Model);
  EXPECT_NE(candidates.front().debug_info.find("utf8-prefix-trimmed"), std::string::npos);
  EXPECT_EQ(candidates.front().debug_info.find("zenzai-degraded"), std::string::npos);
  EXPECT_FALSE(engine->effective_last_error().has_value());
  const auto decode_stats = engine->last_zenzai_decode_stats();
  ASSERT_TRUE(decode_stats.has_value());
  EXPECT_TRUE(decode_stats->deadline_exceeded);

  auto invalid = engine->QueryCandidates("ないぶむこう", "", kNowBase + 1);
  ASSERT_FALSE(invalid.empty());
  EXPECT_EQ(invalid.front().surface, "ないぶむこう");
  EXPECT_NE(invalid.front().debug_info.find("invalid-utf8-surface"), std::string::npos);
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_NE(engine->effective_last_error()->find("invalid-utf8-surface"), std::string::npos);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

// DEV-2637 (benchmark spec section 6.3): the result says whether the model converter answered the
// reading with its fallback's candidates, also when the cut to max_candidates left none of them.
TEST(InferenceEngineTest, TheResultSaysTheModelFellBackEvenWithoutAMarkedCandidateLeft) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::UserDictionary dictionary(temp.File("user.json"),
                                               &azookey::learning::test::Crypto());
  ASSERT_TRUE(dictionary.Load());
  auto engine = MakeEngine(store);
  engine->SetUserDictionary(&dictionary);
  // Five words of one reading fill a window of five candidates.
  for (const char* surface : {"今日は", "京は", "教派", "強は", "共は"}) {
    azookey::learning::UserWord word;
    word.word = surface;
    word.ruby = "きょうは";
    ASSERT_TRUE(engine->AddUserWord(word));
  }
  const auto query = [&engine](const std::string& kana, const std::atomic<bool>* cancel = nullptr) {
    return engine->QueryCandidatesEx(kana, "", kNowBase, cancel, 5);
  };
  const auto marked = [](const azookey::core::Candidate& c) {
    return c.debug_info.find("zenzai-degraded") != std::string::npos ||
           c.debug_info.find("zenzai-deadline-fallback") != std::string::npos;
  };
  // Without a model the fallback converter is not the model's fallback.
  EXPECT_FALSE(query("きょうは").model_fell_back);

  const std::string model_path = temp.File("model.gguf");
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  EXPECT_FALSE(query("にほんご").model_fell_back);
  // The deadline cut the decode off, but its best-so-far beam answers.
  const auto cut_off = query("ちゅうだん");
  EXPECT_TRUE(cut_off.model_deadline_exceeded);
  EXPECT_FALSE(cut_off.model_fell_back);
  // The deadline passed before the first beam step: zenzai-deadline-fallback.
  EXPECT_TRUE(query("じかんぎれ").model_fell_back);
  // The mock generates nothing: zenzai-degraded, and the five words push every marked one out.
  const auto degraded = query("きょうは");
  ASSERT_EQ(degraded.candidates.size(), 5u);
  EXPECT_TRUE(std::none_of(degraded.candidates.begin(), degraded.candidates.end(), marked));
  EXPECT_TRUE(degraded.model_fell_back);
  const std::atomic<bool> canceled{true};
  EXPECT_FALSE(query("じかんぎれ", &canceled).model_fell_back);

  // The model converter itself throws (here its fallback does), and the engine converts again
  // with the fallback converter. No candidate carries a mark then.
  azookey::host::InferenceEngine throwing(std::make_unique<ThrowOnceConverter>(), nullptr, {});
  ASSERT_TRUE(throwing.LoadModelWithResult(options).ok);
  const auto recovered = throwing.QueryCandidatesEx("にほん", "", kNowBase, nullptr, 5);
  ASSERT_FALSE(recovered.candidates.empty());
  EXPECT_TRUE(std::none_of(recovered.candidates.begin(), recovered.candidates.end(), marked));
  EXPECT_TRUE(recovered.model_fell_back);
}

// DEV-1700: a deadline that passes before the first beam step leaves no beam to return. The
// fallback candidates stand in, and the cut-off is still not a degradation (spec 8.2).
TEST(InferenceEngineTest, DeadlineBeforeFirstBeamStepFallsBackWithoutDegrading) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_deadline_no_beam.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_deadline_no_beam_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  const auto candidates = engine->QueryCandidates("じかんぎれ", "", kNowBase);
  ASSERT_FALSE(candidates.empty());
  EXPECT_EQ(candidates.front().surface, "じかんぎれ");
  EXPECT_NE(candidates.front().source, azookey::core::CandidateSource::Model);
  EXPECT_NE(candidates.front().debug_info.find("zenzai-deadline-fallback"), std::string::npos);
  EXPECT_EQ(candidates.front().debug_info.find("zenzai-degraded"), std::string::npos);
  EXPECT_FALSE(engine->effective_last_error().has_value());
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);
  const auto decode_stats = engine->last_zenzai_decode_stats();
  ASSERT_TRUE(decode_stats.has_value());
  EXPECT_TRUE(decode_stats->deadline_exceeded);

  // Nor is such a cut-off evidence of recovery: an earlier degradation stays reported.
  (void)engine->QueryCandidates("むこう", "", kNowBase + 1);
  ASSERT_TRUE(engine->effective_last_error().has_value());
  (void)engine->QueryCandidates("じかんぎれ", "", kNowBase + 2);
  ASSERT_TRUE(engine->effective_last_error().has_value());
  EXPECT_NE(engine->effective_last_error()->find("invalid-utf8-surface"), std::string::npos);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, DeadlineCutBeamRanksBehindCompletedZenzaiCandidate) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_unfinished_rank.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_unfinished_rank_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  const auto candidates = engine->QueryCandidates("うちきり", "", kNowBase, nullptr, 10, false);
  const auto find = [&](const std::string& surface) {
    return std::find_if(candidates.begin(), candidates.end(),
                        [&](const auto& c) { return c.surface == surface; });
  };
  const auto completed = find("協議する");
  const auto cut = find("協議す");
  ASSERT_NE(completed, candidates.end());
  ASSERT_NE(cut, candidates.end());
  EXPECT_LT(completed, cut);
  EXPECT_LE(cut->score, completed->score);
  EXPECT_NE(cut->debug_info.find("unfinished"), std::string::npos);
  EXPECT_EQ(completed->debug_info.find("unfinished"), std::string::npos);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, UnfinishedCandidatesFollowEveryCompletedCandidate) {
  std::vector<azookey::core::Candidate> candidates(4);
  candidates[0].surface = "協議す";
  candidates[0].score = 1.39;
  candidates[1].surface = "協議する";
  candidates[1].score = 1.20;
  candidates[2].surface = "競技する";
  candidates[2].score = 0.90;
  candidates[3].surface = "協議し";
  candidates[3].score = 0.50;

  const auto ranked =
      azookey::host::RankUnfinishedBehindCompleted(candidates, {true, false, false, true});

  ASSERT_EQ(ranked.size(), 4u);
  EXPECT_EQ(ranked[0].surface, "協議する");
  EXPECT_EQ(ranked[1].surface, "競技する");
  EXPECT_EQ(ranked[2].surface, "協議す");
  EXPECT_DOUBLE_EQ(ranked[2].score, 0.90);
  EXPECT_NE(ranked[2].debug_info.find("unfinished"), std::string::npos);
  EXPECT_EQ(ranked[3].surface, "協議し");
  EXPECT_DOUBLE_EQ(ranked[3].score, 0.50);
  EXPECT_TRUE(ranked[0].debug_info.empty());
}

TEST(InferenceEngineTest, UnfinishedCandidatesKeepScoresWithoutCompletedCandidate) {
  std::vector<azookey::core::Candidate> candidates(1);
  candidates[0].surface = "日本語";
  candidates[0].score = 1.2;

  const auto ranked = azookey::host::RankUnfinishedBehindCompleted(candidates, {true});

  ASSERT_EQ(ranked.size(), 1u);
  EXPECT_DOUBLE_EQ(ranked[0].score, 1.2);
  EXPECT_THROW(azookey::host::RankUnfinishedBehindCompleted(candidates, {}), std::invalid_argument);
}

#ifdef AZOOKEY_AI_TEST_MODEL
// Exercises the beam loop wiring (end-of-sequence cost and stop condition) that the pure
// function tests above cannot reach. Runs only when a real Zenzai model is configured.
TEST(InferenceEngineTest, RealZenzaiNBestKeepsReadingTail) {
  const char* lpath = "azookey_host_engine_zenzai_real_tail.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::host::ModelLoadOptions options;
  options.path = AZOOKEY_AI_TEST_MODEL;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  const auto candidates = engine->QueryCandidates("けいやくこうしんのじょうけんをきょうぎする", "",
                                                  kNowBase, nullptr, 5, false);
  ASSERT_FALSE(candidates.empty());
  EXPECT_EQ(candidates.front().surface, "契約更新の条件を協議する");

  RemoveProtectedStoreFile(lpath);
}

// DEV-1648: a sentence with particles, which no single dictionary entry spells,
// converts in live conversion instead of coming back as the kana typed.
TEST(InferenceEngineTest, RealZenzaiLiveConversionConvertsSentence) {
  const char* lpath = "azookey_host_engine_zenzai_real_live.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::host::ModelLoadOptions options;
  options.path = AZOOKEY_AI_TEST_MODEL;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  const std::string kana = "きょうはいいてんき";
  const auto live = engine->QueryLiveConversion(kana, "", kNowBase, nullptr);
  ASSERT_TRUE(live);
  RecordProperty("live_surface", live->surface);
  EXPECT_NE(live->surface, kana);
  EXPECT_EQ(live->source, azookey::core::CandidateSource::Model);

  RemoveProtectedStoreFile(lpath);
}
#endif

TEST(InferenceEngineTest, RecommendsAvailableZenzaiThreadsCappedAtEight) {
  EXPECT_EQ(azookey::host::RecommendedZenzaiThreadCount(0), 1);
  EXPECT_EQ(azookey::host::RecommendedZenzaiThreadCount(2), 2);
  EXPECT_EQ(azookey::host::RecommendedZenzaiThreadCount(6), 6);
  EXPECT_EQ(azookey::host::RecommendedZenzaiThreadCount(8), 8);
  EXPECT_EQ(azookey::host::RecommendedZenzaiThreadCount(20), 8);
}

TEST(InferenceEngineTest, FindsCommonPromptTokenPrefix) {
  EXPECT_EQ(azookey::host::CommonPrefixLength({}, {}), 0u);
  EXPECT_EQ(azookey::host::CommonPrefixLength({1, 2, 3}, {1, 2, 4}), 2u);
  EXPECT_EQ(azookey::host::CommonPrefixLength({1, 2}, {1, 2, 3}), 2u);
  EXPECT_EQ(azookey::host::CommonPrefixLength({1, 2, 3}, {1}), 1u);
  EXPECT_EQ(azookey::host::CommonPrefixLength({1}, {2}), 0u);
}

TEST(InferenceEngineTest, RetainsPromptPrefixOnlyWhenLogitsCanBeServed) {
  // Without cached logits the final prompt token is re-decoded, so its logits are observable.
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1, 2, 3}, {1, 2, 3}, false), 2u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1, 2, 3}, {1, 2, 3}, true), 3u);
  // A prompt that only extends or diverges from the cache never reuses its last token.
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1, 2}, {1, 2, 3}, true), 2u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1, 2, 3}, {1, 2}, true), 1u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1, 2, 3}, {1, 2, 4}, true), 2u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1}, {2}, true), 0u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({}, {1, 2}, true), 0u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1, 2}, {}, true), 0u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1}, {1}, true), 1u);
  EXPECT_EQ(azookey::host::RetainedPromptPrefixLength({1}, {1}, false), 0u);
}

TEST(InferenceEngineTest, PlansInitialBeamSequencesFromPromptRoot) {
  const auto plan = azookey::host::PlanBeamSequenceAssignments({0, 0, 0, 0}, {});

  EXPECT_EQ(plan.assignments, (std::vector<int32_t>{1, 2, 3, 4}));
  EXPECT_TRUE(plan.releases.empty());
  EXPECT_EQ(plan.copies,
            (std::vector<azookey::host::BeamSequenceCopy>{{0, 1}, {0, 2}, {0, 3}, {0, 4}}));
}

TEST(InferenceEngineTest, PlansBeamSequenceRetentionReleaseAndCopiesDeterministically) {
  const auto plan = azookey::host::PlanBeamSequenceAssignments({1, 1, 2, 2}, {1, 2, 3, 4});

  EXPECT_EQ(plan.assignments, (std::vector<int32_t>{1, 3, 2, 4}));
  EXPECT_EQ(plan.releases, (std::vector<int32_t>{3, 4}));
  EXPECT_EQ(plan.copies, (std::vector<azookey::host::BeamSequenceCopy>{{1, 3}, {2, 4}}));
}

TEST(InferenceEngineTest, PlansPrunedBeamSequencesWithoutUnnecessaryCopies) {
  const auto plan = azookey::host::PlanBeamSequenceAssignments({2, 1}, {1, 2, 3, 4});

  EXPECT_EQ(plan.assignments, (std::vector<int32_t>{2, 1}));
  EXPECT_EQ(plan.releases, (std::vector<int32_t>{3, 4}));
  EXPECT_TRUE(plan.copies.empty());
}

TEST(InferenceEngineTest,
     CompletedBeamPaysForEndOfSequenceSoTruncatedReadingRanksBelowFullReading) {
  using azookey::host::BeamRankScore;
  using azookey::host::CompletedBeamScore;
  // 「…協議す」 ends one character early: its prefix is confident but the model does not
  // expect end-of-sequence after it. 「…協議する」 ends where the model expects it to.
  const auto truncated = CompletedBeamScore(-0.0034, 11, -6.0);
  const auto full = CompletedBeamScore(-0.0040, 12, -0.001);

  EXPECT_DOUBLE_EQ(truncated.total_logprob, -6.0034);
  EXPECT_EQ(truncated.token_count, 12);
  EXPECT_GT(BeamRankScore(full.total_logprob, full.token_count),
            BeamRankScore(truncated.total_logprob, truncated.token_count));
  // Without the end-of-sequence cost the truncated prefix would rank first.
  EXPECT_GT(BeamRankScore(-0.0034, 11), BeamRankScore(-0.0040, 12));
  EXPECT_EQ(BeamRankScore(0.0, 0), -std::numeric_limits<double>::infinity());
}

TEST(InferenceEngineTest, BeamSearchKeepsGoingWhileActiveBeamOutranksCompletedQuota) {
  using azookey::host::ShouldStopBeamSearch;
  // Four truncated hypotheses completed in the same step; the full reading is still active.
  EXPECT_FALSE(ShouldStopBeamSearch({-0.50, -0.52, -0.55, -0.60}, {-0.0003, -0.9}, 4));
  EXPECT_FALSE(ShouldStopBeamSearch({-0.01, -0.02, -0.03}, {-5.0}, 4));
  EXPECT_FALSE(ShouldStopBeamSearch({-0.01}, {}, 0));
}

TEST(InferenceEngineTest, BeamSearchStopsWhenNoActiveBeamOutranksWeakestKeptCompletion) {
  using azookey::host::ShouldStopBeamSearch;
  EXPECT_TRUE(ShouldStopBeamSearch({-0.0004, -0.50, -0.52, -0.55}, {-0.60, -0.9}, 4));
  EXPECT_TRUE(ShouldStopBeamSearch({-0.10}, {}, 1));
  // Only the best `candidate_limit` completions are kept, so the threshold is the 4th best.
  EXPECT_FALSE(ShouldStopBeamSearch({-5.0, -0.1, -0.2, -0.3, -0.4}, {-0.35}, 4));
  EXPECT_TRUE(ShouldStopBeamSearch({-5.0, -0.1, -0.2, -0.3, -0.4}, {-0.45}, 4));
}

TEST(InferenceEngineTest, ModelConversionDeadlineUsesSixHundredMillisecondBudget) {
  const char* lpath = "azookey_host_engine_model_budget.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());

  auto converter = std::make_unique<DeadlineCapturingConverter>();
  auto* converter_ptr = converter.get();
  azookey::host::EngineConfig config;
  azookey::host::InferenceEngine engine(std::move(converter), &store, config);

  const auto candidates = engine.QueryCandidates("にほんご", "", kNowBase);

  ASSERT_FALSE(candidates.empty());
  EXPECT_EQ(candidates.front().source, azookey::core::CandidateSource::Model);
  EXPECT_TRUE(converter_ptr->saw_deadline());
  EXPECT_LE(converter_ptr->remaining_budget(), std::chrono::milliseconds(600));
  EXPECT_GE(converter_ptr->remaining_budget(), std::chrono::milliseconds(500));

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, ZenzaiCandidateLimitCountsOnlySaneUniqueCandidates) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_zenzai_sane_unique.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_sane_unique_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  auto live = engine->QueryCandidates("せいん", "", kNowBase, nullptr, 1, true);
  ASSERT_EQ(live.size(), 1u);
  EXPECT_EQ(live.front().surface, "正しい");
  EXPECT_EQ(live.front().source, azookey::core::CandidateSource::Model);
  EXPECT_FALSE(engine->effective_last_error().has_value());

  auto nbest = engine->QueryCandidates("じゅうふく", "", kNowBase + 1, nullptr, 2, false);
  ASSERT_EQ(nbest.size(), 2u);
  EXPECT_EQ(nbest.front().surface, "重複");
  EXPECT_EQ(nbest.front().source, azookey::core::CandidateSource::Model);
  EXPECT_NE(std::find_if(nbest.begin(), nbest.end(),
                         [](const auto& candidate) {
                           return candidate.surface == "別候補" &&
                                  candidate.source == azookey::core::CandidateSource::Model;
                         }),
            nbest.end());
  EXPECT_FALSE(engine->effective_last_error().has_value());

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadModelRejectsInvalidGguf) {
  const char* lpath = "azookey_host_engine_load_invalid.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_invalid_zenzai.gguf");
  {
    std::ofstream out(model_path, std::ios::binary);
    out << "not gguf";
  }

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  const auto result = engine->LoadModelWithResult(options);
  EXPECT_FALSE(result.ok);
  EXPECT_TRUE(result.error.has_value());
  EXPECT_FALSE(engine->model_loaded());

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, VulkanFailureFallsBackToCpuAndRetainsHealthError) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture only exercises the mock control path.";
  }
  const char* learning_path = "azookey_host_engine_vulkan_fallback.tsv";
  std::remove(learning_path);
  azookey::learning::LearningStore store(learning_path, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  const auto model_path = TempPath("azookey_vulkan_fallback.gguf");
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Vulkan;
  const auto result = engine->LoadModelWithResult(options);
  ASSERT_TRUE(result.ok);
  ASSERT_TRUE(result.error);
  EXPECT_NE(result.error->find("Vulkan"), std::string::npos);
  EXPECT_EQ(engine->backend(), azookey::host::BackendKind::Cpu);
  EXPECT_TRUE(engine->model_loaded());
  EXPECT_EQ(engine->health_snapshot().last_error, result.error);

  // A later successful explicit CPU load recovers Health.
  options.backend = azookey::host::BackendKind::Cpu;
  EXPECT_TRUE(engine->LoadModelWithResult(options).ok);
  EXPECT_FALSE(engine->health_snapshot().last_error);
  std::remove(model_path.c_str());
  std::remove(learning_path);
}

TEST(InferenceEngineTest, FailedVulkanAndCpuLoadsReturnFixedError) {
  const char* learning_path = "azookey_host_engine_both_backends_fail.tsv";
  std::remove(learning_path);
  azookey::learning::LearningStore store(learning_path, &azookey::learning::test::Crypto());
  const auto model_path = TempPath("azookey_both_backends_fail.gguf");
  WriteMinimalGguf(model_path);
  for (const bool unknown_exception : {false, true}) {
    auto engine = MakeEngine(store);
    azookey::host::ModelLoadOptions options;
    options.path = model_path;
    options.backend = azookey::host::BackendKind::Vulkan;
    std::vector<azookey::host::BackendKind> attempts;
    options.before_load_for_tests = [&](azookey::host::BackendKind backend) {
      attempts.push_back(backend);
      if (backend == azookey::host::BackendKind::Vulkan) {
        if (unknown_exception) {
          throw 42;
        }
        throw std::runtime_error("Vulkan test failure");
      }
      throw std::runtime_error("CPU test failure");
    };
    const auto result = engine->LoadModelWithResult(options);
    EXPECT_FALSE(result.ok);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(*result.error, "Vulkan: exception; CPU: exception");
    EXPECT_EQ(result.error->find("Vulkan test failure"), std::string::npos);
    EXPECT_EQ(result.error->find("CPU test failure"), std::string::npos);
    EXPECT_EQ(result.error->find(model_path), std::string::npos);
    EXPECT_EQ(attempts, (std::vector<azookey::host::BackendKind>{azookey::host::BackendKind::Vulkan,
                                                                 azookey::host::BackendKind::Cpu}));
    EXPECT_FALSE(engine->model_loaded());
    EXPECT_EQ(engine->backend(), azookey::host::BackendKind::Cpu);
    EXPECT_EQ(engine->health_snapshot().last_error, result.error);
  }
  std::remove(model_path.c_str());
  std::remove(learning_path);
}

// docs/model-management-spec.md section 5.3: a failed backend load logs
// reason=backend_load_failed with fixed words only (dev-infrastructure-spec 7.6).
namespace {

// Every file name carries `tag`: CTest runs each test in its own process, in parallel, so two
// tests sharing a name would delete each other's model file.
std::vector<std::string> LoadFailureLogLines(const std::string& tag,
                                             azookey::host::BackendKind requested) {
  const auto model_path = TempPath(("azookey_backend_load_failure_" + tag + ".gguf").c_str());
  const auto log_path = TempPath(("azookey_backend_load_failure_" + tag + ".jsonl").c_str());
  const auto learning_path = TempPath(("azookey_backend_load_failure_" + tag + ".tsv").c_str());
  std::remove(model_path.c_str());
  std::remove(log_path.c_str());
  WriteMinimalGguf(model_path);
  std::remove(learning_path.c_str());
  azookey::learning::LearningStore store(learning_path, &azookey::learning::test::Crypto());
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store,
                                        {}, &logger);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = requested;
  options.before_load_for_tests = [&](azookey::host::BackendKind backend) {
    if (backend == azookey::host::BackendKind::Vulkan) {
      throw std::runtime_error("Vulkan test failure");
    }
    throw std::runtime_error("CPU test failure");
  };
  EXPECT_FALSE(engine.LoadModelWithResult(options).ok);

  std::vector<std::string> lines;
  std::ifstream stream(log_path);
  for (std::string line; std::getline(stream, line);) {
    lines.push_back(line);
  }
  std::remove(model_path.c_str());
  std::remove(learning_path.c_str());
  std::remove(log_path.c_str());
  return lines;
}

void ExpectNoLoadFailureLeak(const std::string& line) {
  EXPECT_EQ(line.find("Vulkan test failure"), std::string::npos);
  EXPECT_EQ(line.find("CPU test failure"), std::string::npos);
  EXPECT_EQ(line.find("azookey_backend_load_failure_"), std::string::npos);
  EXPECT_EQ(line.find("model initialization failed"), std::string::npos);
}

}  // namespace

TEST(InferenceEngineTest, FailedVulkanAndCpuLoadsLogBackendLoadFailed) {
  const auto lines = LoadFailureLogLines("both", azookey::host::BackendKind::Vulkan);
  int matched = 0;
  for (const auto& line : lines) {
    if (line.find("\"reason\":\"backend_load_failed\"") == std::string::npos) continue;
    ++matched;
    EXPECT_NE(line.find("\"result\":\"error\""), std::string::npos);
    EXPECT_NE(line.find("\"error_code\":\"business\""), std::string::npos);
    EXPECT_NE(line.find("\"backend\":\"cpu\""), std::string::npos);
    EXPECT_NE(line.find("\"fallback\":\"vulkan_then_cpu\""), std::string::npos);
    ExpectNoLoadFailureLeak(line);
  }
  EXPECT_EQ(matched, 1);
}

TEST(InferenceEngineTest, FailedCpuLoadLogsBackendLoadFailed) {
  const auto lines = LoadFailureLogLines("cpu", azookey::host::BackendKind::Cpu);
  int matched = 0;
  for (const auto& line : lines) {
    if (line.find("\"reason\":\"backend_load_failed\"") == std::string::npos) continue;
    ++matched;
    EXPECT_NE(line.find("\"result\":\"error\""), std::string::npos);
    EXPECT_NE(line.find("\"error_code\":\"business\""), std::string::npos);
    EXPECT_NE(line.find("\"backend\":\"cpu\""), std::string::npos);
    EXPECT_NE(line.find("\"fallback\":\"none\""), std::string::npos);
    ExpectNoLoadFailureLeak(line);
  }
  EXPECT_EQ(matched, 1);
}

TEST(InferenceEngineTest, LoadModelCudaFallsBackToCpuForNow) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_load_cuda.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_cuda_fallback_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cuda;
  options.n_gpu_layers = 35;

  const auto result = engine->LoadModelWithResult(options);
  EXPECT_TRUE(result.ok);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_NE(result.error->find("CUDA backend is not linked yet"), std::string::npos);
  EXPECT_EQ(engine->backend(), azookey::host::BackendKind::Cpu);
  EXPECT_EQ(engine->config().model_path, model_path);
  ASSERT_TRUE(engine->config().n_gpu_layers.has_value());
  EXPECT_EQ(engine->config().n_gpu_layers.value(), 35);
  EXPECT_TRUE(engine->model_loaded());
  EXPECT_FALSE(engine->last_error().has_value());

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadModelFailureKeepsPreviouslyLoadedModel) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_reload_failure.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_reload_success_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions good;
  good.path = model_path;
  EnableMockZenzaiCandidatesForTests(good);
  ASSERT_TRUE(engine->LoadModelWithResult(good).ok);
  ASSERT_TRUE(engine->model_loaded());

  azookey::host::ModelLoadOptions bad;
  bad.path = TempPath("azookey_missing_after_success.gguf");
  const auto failed = engine->LoadModelWithResult(bad);
  EXPECT_FALSE(failed.ok);
  EXPECT_TRUE(engine->model_loaded());
  EXPECT_FALSE(engine->last_error().has_value());

  auto cands = engine->QueryCandidates("にほんご", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  EXPECT_EQ(cands.front().surface, "日本語");
  EXPECT_NE(cands.front().debug_info.find("zenzai;lp="), std::string::npos);
  EXPECT_NE(std::find_if(cands.begin(), cands.end(),
                         [](const auto& candidate) {
                           return candidate.surface == "日本語入力" &&
                                  candidate.source == azookey::core::CandidateSource::Model;
                         }),
            cands.end());

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

// DEV-1599 (docs/copilot-pc-backend-spec.md section 6.2): on the Fast lane Zenzai converts with a
// single beam and returns one candidate; the Heavy lane keeps the full beam and its result.
TEST(InferenceEngineTest, FastLaneConvertsWithASingleZenzaiBeam) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_fast_lane_beam.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  const std::string model_path = TempPath("azookey_fast_lane_beam_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  const auto model_surfaces = [](const std::vector<azookey::core::Candidate>& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& candidate : candidates) {
      if (candidate.source == azookey::core::CandidateSource::Model) {
        surfaces.push_back(candidate.surface);
      }
    }
    return surfaces;
  };
  const auto default_lane = engine->QueryCandidates("にほんご", "", kNowBase);

  auto config = engine->config();
  config.inference_lane = azookey::host::InferenceLane::Heavy;
  engine->ApplyConfig(config);
  const auto heavy = engine->QueryCandidates("にほんご", "", kNowBase);
  EXPECT_EQ(model_surfaces(heavy), (std::vector<std::string>{"日本語", "日本語入力"}));
  ASSERT_EQ(heavy.size(), default_lane.size());
  for (size_t i = 0; i < heavy.size(); ++i) {
    EXPECT_EQ(heavy[i].surface, default_lane[i].surface);
    EXPECT_DOUBLE_EQ(heavy[i].score, default_lane[i].score);
  }

  config.inference_lane = azookey::host::InferenceLane::Fast;
  engine->ApplyConfig(config);
  const auto fast = engine->QueryCandidates("にほんご", "", kNowBase);
  EXPECT_EQ(model_surfaces(fast), (std::vector<std::string>{"日本語"}));
  ASSERT_FALSE(fast.empty());
  EXPECT_EQ(fast.front().surface, "日本語");

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

// DEV-1599: a new thread count reaches the loaded model when the config is applied, without
// waiting for the next model load. A config without a count leaves it as it is.
TEST(InferenceEngineTest, ApplyConfigSetsTheLoadedModelThreadCount) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_apply_threads.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  EXPECT_FALSE(engine->model_thread_count().has_value());
  const std::string model_path = TempPath("azookey_apply_threads_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.n_threads = 8;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  EXPECT_EQ(engine->model_thread_count(), 8);

  auto config = engine->config();
  config.inference_threads = 2;
  engine->ApplyConfig(config);
  EXPECT_EQ(engine->model_thread_count(), 2);
  EXPECT_EQ(engine->config().inference_threads, 2);

  config.inference_threads.reset();
  engine->ApplyConfig(config);
  EXPECT_EQ(engine->model_thread_count(), 2);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

// DEV-1684: a thread count applied while a model is loading is the one the loaded model and the
// config keep; the load does not write back the count it started with.
TEST(InferenceEngineTest, ApplyConfigDuringModelLoadKeepsTheNewThreadCount) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_apply_threads_during_load.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  const std::string model_path = TempPath("azookey_apply_threads_during_load_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.n_threads = 8;
  EnableMockZenzaiCandidatesForTests(options);

  // A failed load writes the model fields back too, and keeps the applied count as well.
  azookey::host::ModelLoadOptions missing = options;
  missing.path = TempPath("azookey_apply_threads_during_load_missing.gguf");
  std::remove(missing.path.c_str());
  missing.before_probe_for_tests = [&] {
    auto config = engine->config();
    config.inference_threads = 3;
    engine->ApplyConfig(config);
  };
  EXPECT_FALSE(engine->LoadModelWithResult(missing).ok);
  EXPECT_EQ(engine->config().inference_threads, 3);

  // The first load starts from no model, the second reloads over a loaded one.
  for (const int32_t applied : {2, 4}) {
    SCOPED_TRACE(applied);
    options.before_load_for_tests = [&](azookey::host::BackendKind) {
      auto config = engine->config();
      config.inference_threads = applied;
      engine->ApplyConfig(config);
    };
    ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
    EXPECT_EQ(engine->config().inference_threads, applied);
    EXPECT_EQ(engine->model_thread_count(), applied);
  }

  // A load that the config did not change mid-way keeps its own count.
  options.before_load_for_tests = nullptr;
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  EXPECT_EQ(engine->config().inference_threads, 8);
  EXPECT_EQ(engine->model_thread_count(), 8);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadModelSuccessDoesNotChainWrappers) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_reload_success.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_reload_chain_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  auto cands = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_FALSE(cands.empty());
  const auto& debug = cands.front().debug_info;
  EXPECT_NE(debug.find("zenzai-degraded"), std::string::npos);
  EXPECT_EQ(CountOccurrences(debug, "zenzai-degraded"), 1u);

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, UserDictionaryDuplicateKeepsUserSourceOverZenzaiModel) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const char* lpath = "azookey_host_engine_user_dict_zenzai_dedup.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string udict_path =
      (std::filesystem::temp_directory_path() / "azookey_host_engine_user_zenzai.json").string();
  RemoveProtectedStoreFile(udict_path);
  azookey::learning::UserDictionary dict(udict_path, &azookey::learning::test::Crypto());
  azookey::learning::UserWord w;
  w.word = "日本語";
  w.ruby = "にほんご";
  w.value = -3.0;
  dict.Add(w);
  engine->SetUserDictionary(&dict);

  const std::string model_path = TempPath("azookey_user_dict_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine->LoadModelWithResult(options).ok);

  auto cands = engine->QueryCandidates("にほんご", "", kNowBase);
  const auto user_candidate = std::find_if(cands.begin(), cands.end(), [](const auto& candidate) {
    return candidate.surface == "日本語";
  });
  ASSERT_NE(user_candidate, cands.end());
  EXPECT_EQ(user_candidate->source, azookey::core::CandidateSource::UserDictionary);
  EXPECT_NE(user_candidate->debug_info.find("user-dict"), std::string::npos);
  EXPECT_NE(user_candidate->debug_info.find("dup:zenzai"), std::string::npos);
  EXPECT_NE(std::find_if(cands.begin(), cands.end(),
                         [](const auto& candidate) {
                           return candidate.surface == "日本語入力" &&
                                  candidate.source == azookey::core::CandidateSource::Model;
                         }),
            cands.end());

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(udict_path);
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, LoadModelStateAccessorsThreadedSmoke) {
  const char* lpath = "azookey_host_engine_load_threaded.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  std::thread writer([&engine]() {
    for (int i = 0; i < 100; ++i) {
      azookey::host::ModelLoadOptions options;
      options.path = "azookey_missing_zenzai_model_threaded.gguf";
      options.backend =
          (i % 2 == 0) ? azookey::host::BackendKind::Cpu : azookey::host::BackendKind::Cuda;
      options.n_gpu_layers = i;
      engine->LoadModel(options);
    }
  });

  std::thread reader([&engine]() {
    for (int i = 0; i < 100; ++i) {
      (void)engine->backend();
      (void)engine->config();
      (void)engine->model_loaded();
      (void)engine->last_error();
    }
  });

  writer.join();
  reader.join();
  EXPECT_FALSE(engine->model_loaded());

  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, QueryCandidatesKeepsHealthAndModelSwapResponsive) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  using namespace std::chrono_literals;

  const char* lpath = "azookey_host_engine_query_load_responsive.tsv";
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());

  auto converter = std::make_unique<BlockingConverter>();
  auto* blocking_converter = converter.get();
  azookey::host::EngineConfig cfg;
  azookey::host::InferenceEngine engine(std::move(converter), &store, cfg);

  const std::string model_path = TempPath("azookey_query_load_responsive.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  std::vector<azookey::core::Candidate> query_result;
  std::thread query_thread(
      [&]() { query_result = engine.QueryCandidates("にほん", "", kNowBase); });

  const bool query_entered = blocking_converter->WaitUntilEntered(1s);
  EXPECT_TRUE(query_entered);

  auto health_future = std::async(std::launch::async, [&]() { return engine.health_snapshot(); });
  const bool health_ready = health_future.wait_for(100ms) == std::future_status::ready;
  EXPECT_TRUE(health_ready) << "Health must not wait for a long converter call";
  if (health_ready) {
    EXPECT_FALSE(health_future.get().model_loaded);
  }

  std::promise<void> load_started_promise;
  auto load_started = load_started_promise.get_future();
  auto load_future = std::async(std::launch::async, [&]() {
    load_started_promise.set_value();
    azookey::host::ModelLoadOptions options;
    options.path = model_path;
    return engine.LoadModelWithResult(options);
  });

  const bool load_started_ready = load_started.wait_for(1s) == std::future_status::ready;
  EXPECT_TRUE(load_started_ready);
  const bool load_ready = load_future.wait_for(1s) == std::future_status::ready;
  EXPECT_TRUE(load_ready) << "Model replacement must not wait for the old converter call";

  blocking_converter->Release();
  query_thread.join();

  const auto load_result = load_future.get();
  EXPECT_TRUE(load_result.ok);
  EXPECT_TRUE(engine.model_loaded());
  ASSERT_FALSE(query_result.empty());
  EXPECT_EQ(query_result.front().debug_info, "blocking-converter");

  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

// ---- M35: typo correction ----

namespace {

// A converter with a real lexicon, so Contains() can tell a dictionary entry
// from a word the engine has only seen committed.
std::unique_ptr<azookey::core::SimpleConverter> MakeConverterWithDictionary(
    const std::vector<std::pair<std::string, std::string>>& entries) {
  ScopedTempDirectory temp;
  const auto path = temp.File("dictionary.tsv");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    for (const auto& entry : entries) {
      out << entry.first << '\t' << entry.second << "\t2.0\n";
    }
    out.close();
    if (!out) {
      ADD_FAILURE() << "Could not write engine test dictionary: " << path;
      return std::make_unique<azookey::core::SimpleConverter>();
    }
  }
  auto converter = std::make_unique<azookey::core::SimpleConverter>();
  EXPECT_TRUE(converter->LoadFromTsv(path)) << "Could not load engine test dictionary: " << path;
  return converter;
}

std::unique_ptr<azookey::host::InferenceEngine> MakeEngineWithConverter(
    std::unique_ptr<azookey::core::IConverter> converter, azookey::learning::LearningStore& store,
    azookey::host::EngineConfig cfg) {
  return std::make_unique<azookey::host::InferenceEngine>(std::move(converter), &store, cfg);
}

bool HasCandidateMarked(const std::vector<azookey::core::Candidate>& candidates,
                        const std::string& mark) {
  return std::any_of(candidates.begin(), candidates.end(),
                     [&](const auto& c) { return c.debug_info == mark; });
}

// The reading pairs a fresh load of the typo store finds on disk.
size_t SavedTypoPairs(const std::string& v1_path, const azookey::learning::ByteCrypto& crypto =
                                                      azookey::learning::test::Crypto()) {
  azookey::learning::TypoLearningStore reloaded(v1_path, &crypto);
  EXPECT_EQ(reloaded.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);
  return reloaded.ReadingPairs().size();
}

// Waits for the flush worker to replace `saved_file` and for a fresh load to
// open the new one. While the replacement is in progress on Windows, reading the
// write time or opening the file can fail for a moment. The file is not opened
// before its write time changes, so these reads do not hold up the replacement.
::testing::AssertionResult WaitForReplacedTypoStore(
    const std::string& v1_path, const std::filesystem::path& saved_file,
    std::filesystem::file_time_type before, std::chrono::seconds limit,
    const azookey::learning::ByteCrypto& crypto = azookey::learning::test::Crypto()) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  bool replaced = false;
  std::error_code error;
  do {
    if (!replaced) {
      const auto written = std::filesystem::last_write_time(saved_file, error);
      replaced = !error && written != before;
    }
    if (replaced) {
      azookey::learning::TypoLearningStore reloaded(v1_path, &crypto);
      if (reloaded.Load(kNowBase).mode == azookey::learning::TypoLearningMode::V2) {
        return ::testing::AssertionSuccess();
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  } while (std::chrono::steady_clock::now() < deadline);
  return ::testing::AssertionFailure()
         << "timed out after " << limit.count() << " s waiting for "
         << (replaced ? "a load to open the replaced " : "a new write time on ") << saved_file
         << (error ? " (last_write_time: " + error.message() + ")" : std::string());
}

uint64_t WallClockEpochSecForTest() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

}  // namespace

TEST(EngineTypoCorrectionTest, SuggestInjectsAMarkedCandidateOnlyOverTheThreshold) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(temp.File("typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.typo_min_count = 3;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"こんにちは", "今日は"}}), store, cfg);
  engine->SetTypoStore(&typo);

  // Below the threshold the pair is accumulated but never applied.
  EXPECT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  EXPECT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  auto below = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_FALSE(HasCandidateMarked(below.candidates, "typo-correction"));

  EXPECT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  auto applied = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_TRUE(HasCandidateMarked(applied.candidates, "typo-correction"));
  // suggest leaves the preedit alone: only auto_replace reports a substitution.
  EXPECT_TRUE(applied.corrected_reading.empty());
  // The marked candidate leads, and it carries the corrected reading.
  ASSERT_FALSE(applied.candidates.empty());
  EXPECT_EQ(applied.candidates.front().debug_info, "typo-correction");
  EXPECT_EQ(applied.candidates.front().reading, "こんにちは");
}

TEST(EngineTypoCorrectionTest, AutoReplaceConvertsTheCorrectedReadingAndReportsIt) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(temp.File("typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "auto_replace";
  cfg.typo_min_count = 2;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"こんにちは", "今日は"}}), store, cfg);
  engine->SetTypoStore(&typo);

  engine->ObserveTypo("こんちには", "こんにちは", kNowBase);
  engine->ObserveTypo("こんちには", "こんにちは", kNowBase);

  auto result = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_EQ(result.corrected_reading, "こんにちは");
  // The whole pipeline ran on the corrected reading, so the dictionary entry
  // for it is present.
  EXPECT_TRUE(std::any_of(result.candidates.begin(), result.candidates.end(),
                          [](const auto& c) { return c.surface == "今日は"; }));

  // M63-B (mixed-english-auto-conversion-spec section 12): a mixed composition
  // is converted as typed.
  azookey::host::MixedConversionOptions as_typed;
  as_typed.typo_correction = false;
  auto typed = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr, 0, false, nullptr,
                                         nullptr, &as_typed);
  EXPECT_TRUE(typed.corrected_reading.empty());
  EXPECT_FALSE(std::any_of(typed.candidates.begin(), typed.candidates.end(),
                           [](const auto& c) { return c.surface == "今日は"; }));
}

TEST(EngineTypoCorrectionTest, OffInjectsNothingAndLearnsNothing) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(temp.File("typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "off";
  cfg.typo_min_count = 1;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"こんにちは", "今日は"}}), store, cfg);
  engine->SetTypoStore(&typo);

  // "off" gates the learning as well as the application.
  EXPECT_FALSE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  EXPECT_EQ(typo.ReadingPairs().size(), 0u);

  // Even with a table populated behind the engine's back, off injects nothing.
  typo.ObserveReadingPair("こんちには", "こんにちは", kNowBase);
  auto result = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_FALSE(HasCandidateMarked(result.candidates, "typo-correction"));
  EXPECT_TRUE(result.corrected_reading.empty());
}

TEST(EngineTypoCorrectionTest, WithoutAStoreQueryIsUnchanged) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  auto engine = MakeEngine(store, cfg);

  auto result = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_TRUE(result.corrected_reading.empty());
  EXPECT_FALSE(HasCandidateMarked(result.candidates, "typo-correction"));
}

// The typo store saves as the learning store does (user-learning-enhancement-
// spec section 3.1.1): the first observation of a burst at once, then every
// learning_flush_every_n observations; FlushLearningStore and the engine's
// destruction save the rest.
TEST(EngineTypoCorrectionTest, ObservationsSaveAtABurstStartThenEveryNOrOnFlush) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_every_n = 3;
  // Long enough that the flush worker does not save during the test.
  cfg.learning_flush_interval_sec = 3600;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);

  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  EXPECT_EQ(SavedTypoPairs(typo_path), 1u);
  ASSERT_TRUE(engine->ObserveTypo("ありがおう", "ありがとう", kNowBase));
  ASSERT_TRUE(engine->ObserveTypo("おはよお", "おはよう", kNowBase));
  EXPECT_EQ(SavedTypoPairs(typo_path), 1u);
  // The third observation since the save.
  ASSERT_TRUE(engine->ObserveTypo("さよおなら", "さようなら", kNowBase));
  EXPECT_EQ(SavedTypoPairs(typo_path), 4u);

  ASSERT_TRUE(engine->ObserveTypo("こんばんわ", "こんばんは", kNowBase));
  EXPECT_EQ(SavedTypoPairs(typo_path), 4u);
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_EQ(SavedTypoPairs(typo_path), 5u);

  ASSERT_TRUE(engine->ObserveTypo("おやすい", "おやすみ", kNowBase));
  EXPECT_EQ(SavedTypoPairs(typo_path), 5u);
  engine.reset();
  EXPECT_EQ(SavedTypoPairs(typo_path), 6u);
}

TEST(EngineTypoCorrectionTest, TheFlushWorkerSavesObservationsAfterTheInterval) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 1;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);

  // The burst start saves the first observation at once.
  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  const auto saved_file = azookey::learning::EncryptedPathFor(typo.paths().v2_store);
  std::error_code error;
  const auto first_save = std::filesystem::last_write_time(saved_file, error);
  ASSERT_FALSE(error);
  ASSERT_TRUE(engine->ObserveTypo("ありがおう", "ありがとう", kNowBase));
  ASSERT_TRUE(
      WaitForReplacedTypoStore(typo_path, saved_file, first_save, std::chrono::seconds(10)));
  EXPECT_EQ(SavedTypoPairs(typo_path), 2u);
}

namespace {

enum class TypoDeletion { Forget, Reset };

void ExpectTypoDeletionAllowsLookup(TypoDeletion operation, bool fail_save) {
  using azookey::host::InferenceEngine;
  using azookey::host::LearningDataStore;
  using namespace std::chrono_literals;

  constexpr auto kStore = LearningDataStore::Typo;
  constexpr auto kWrong = "こんちには";
  constexpr auto kCorrect = "こんにちは";
  constexpr auto kPendingWrong = "ありがおう";
  constexpr auto kPendingCorrect = "ありがとう";
  ScopedTempDirectory temp;
  BlockingLearningSaveCrypto crypto;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &crypto);
  const auto now = WallClockEpochSecForTest();
  ASSERT_EQ(typo.Load(now).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.typo_min_count = 1;
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 3600;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{kCorrect, "今日は"}}), store, cfg);
  engine->SetTypoStore(&typo);
  ASSERT_TRUE(engine->ObserveTypo(kWrong, kCorrect, now));
  ASSERT_TRUE(engine->ObserveTypo(kPendingWrong, kPendingCorrect, now));
  azookey::learning::TypoLearningStore reloaded(typo_path, &crypto);
  ASSERT_EQ(reloaded.Load(now).mode, azookey::learning::TypoLearningMode::V2);
  ASSERT_EQ(reloaded.ReadingPairs().size(), 1u);
  const auto page = engine->ListLearningEntries(kStore, kWrong, 0, 10);
  ASSERT_EQ(page.entries.size(), 1u);
  const auto lookup = [&] {
    auto result = engine->QueryCandidatesEx(kWrong, "", now, nullptr);
    return HasCandidateMarked(result.candidates, "typo-correction");
  };
  ASSERT_TRUE(lookup());

  crypto.Arm(fail_save);
  auto deletion = std::async(std::launch::async, [&] {
    if (operation == TypoDeletion::Reset) {
      return engine->ResetLearningStore(kStore) == (fail_save
                                                        ? InferenceEngine::ResetOutcome::SaveFailed
                                                        : InferenceEngine::ResetOutcome::Reset);
    }
    return engine->ForgetLearningEntry(kStore, page.entries.front().id) ==
           (fail_save ? InferenceEngine::ForgetOutcome::SaveFailed
                      : InferenceEngine::ForgetOutcome::Forgotten);
  });
  if (!crypto.WaitUntilEntered(5s)) {
    crypto.Release();
    deletion.wait();
    FAIL() << "Typo deletion did not reach the persistence barrier";
  }
  auto query = std::async(std::launch::async, lookup);
  const auto query_ready = query.wait_for(2s);
  auto load = std::async(std::launch::async, [&] { return engine->LoadModelWithResult(); });
  const auto load_ready = load.wait_for(2s);
  crypto.Release();

  EXPECT_EQ(query_ready, std::future_status::ready);
  EXPECT_TRUE(query.get()) << "Lookup during deletion should see the published pair";
  EXPECT_EQ(load_ready, std::future_status::ready);
  EXPECT_TRUE(load.get().ok);
  EXPECT_TRUE(deletion.get());
  EXPECT_EQ(lookup(), fail_save);
  ASSERT_EQ(reloaded.Load(now).mode, azookey::learning::TypoLearningMode::V2);
  EXPECT_EQ(reloaded.LookupReadingPair(kWrong, 1, now).has_value(), fail_save);
  EXPECT_EQ(reloaded.LookupReadingPair(kPendingWrong, 1, now).has_value(),
            !fail_save && operation == TypoDeletion::Forget);
  if (fail_save) {
    // The model boundary did not save the old DB. A later flush still can.
    EXPECT_TRUE(engine->FlushLearningStore());
    ASSERT_EQ(reloaded.Load(now).mode, azookey::learning::TypoLearningMode::V2);
    EXPECT_EQ(reloaded.ReadingPairs().size(), 2u);
  }
}

}  // namespace

TEST(EngineTypoCorrectionTest, ForgetAllowsLookupAndModelLoadDuringSave) {
  ExpectTypoDeletionAllowsLookup(TypoDeletion::Forget, false);
}

TEST(EngineTypoCorrectionTest, FailedForgetKeepsThePublishedReadingPair) {
  ExpectTypoDeletionAllowsLookup(TypoDeletion::Forget, true);
}

TEST(EngineTypoCorrectionTest, ResetAllowsLookupAndModelLoadDuringSave) {
  ExpectTypoDeletionAllowsLookup(TypoDeletion::Reset, false);
}

TEST(EngineTypoCorrectionTest, FailedResetKeepsThePublishedReadingPair) {
  ExpectTypoDeletionAllowsLookup(TypoDeletion::Reset, true);
}

// DEV-2631: a lookup that starts while an ordinary save is being written may wait for it, and
// still offers the pair being saved, whether or not the write succeeds.
TEST(EngineTypoCorrectionTest, ALookupDuringASaveOffersThePairBeingSaved) {
  using namespace std::chrono_literals;
  for (const bool fail_save : {false, true}) {
    SCOPED_TRACE(fail_save ? "the save fails" : "the save succeeds");
    ScopedTempDirectory temp;
    BlockingLearningSaveCrypto crypto;
    azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                           &azookey::learning::test::Crypto());
    const auto typo_path = temp.File("typo.tsv");
    azookey::learning::TypoLearningStore typo(typo_path, &crypto);
    ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);
    azookey::host::EngineConfig cfg;
    cfg.typo_correction_mode = "suggest";
    cfg.typo_min_count = 1;
    cfg.learning_flush_every_n = 100;
    cfg.learning_flush_interval_sec = 3600;
    auto engine = MakeEngineWithConverter(MakeConverterWithDictionary({{"ありがとう", "有難う"}}),
                                          store, cfg);
    engine->SetTypoStore(&typo);
    // The burst start saves the first observation, and the second waits for the flush.
    ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
    ASSERT_TRUE(engine->ObserveTypo("ありがおう", "ありがとう", kNowBase));
    ASSERT_EQ(SavedTypoPairs(typo_path, crypto), 1u);

    crypto.Arm(fail_save);
    auto save = std::async(std::launch::async, [&] { return engine->FlushLearningStore(); });
    if (!crypto.WaitUntilEntered(5s)) {
      crypto.Release();
      save.wait();
      FAIL() << "The save did not reach the persistence barrier";
    }
    auto lookup = std::async(std::launch::async, [&] {
      const auto result = engine->QueryCandidatesEx("ありがおう", "", kNowBase, nullptr);
      return HasCandidateMarked(result.candidates, "typo-correction");
    });
    // Time for the lookup to reach the store. Whether it waits there is not part of the contract.
    (void)lookup.wait_for(100ms);
    crypto.Release();

    EXPECT_TRUE(lookup.get());
    EXPECT_EQ(save.get(), !fail_save);
    EXPECT_EQ(SavedTypoPairs(typo_path, crypto), fail_save ? 1u : 2u);
    EXPECT_TRUE(engine->FlushLearningStore());
    EXPECT_EQ(SavedTypoPairs(typo_path, crypto), 2u);
  }
}

// Section 12.12.2: suspension refuses new learning and allows flush and deletion.
TEST(EngineTypoCorrectionTest, SuspensionRefusesLearningButAllowsFlushAndDeletion) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_interval_sec = 3600;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  // Observed at the wall clock: forgetting saves at the wall clock, and the
  // retention limits would drop a kNowBase row there.
  const uint64_t now = WallClockEpochSecForTest();
  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", now));
  ASSERT_TRUE(engine->ObserveTypo("ありがおう", "ありがとう", now));
  ASSERT_EQ(SavedTypoPairs(typo_path), 1u);

  engine->SetTypoWritesSuspended(true);
  EXPECT_TRUE(typo.writes_suspended());
  EXPECT_FALSE(engine->ObserveTypo("おはよお", "おはよう", now));
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_EQ(SavedTypoPairs(typo_path), 2u);
  EXPECT_EQ(typo.ReadingPairs().size(), 2u);

  engine->SetTypoWritesSuspended(false);
  EXPECT_FALSE(typo.writes_suspended());
  EXPECT_TRUE(engine->ObserveTypo("おはよお", "おはよう", now));
  ASSERT_TRUE(engine->FlushLearningStore());
  ASSERT_EQ(SavedTypoPairs(typo_path), 3u);

  engine->SetTypoWritesSuspended(true);
  const auto listed =
      engine->ListLearningEntries(azookey::host::LearningDataStore::Typo, "", 0, 10);
  ASSERT_EQ(listed.entries.size(), 3u);
  EXPECT_EQ(engine->ForgetLearningEntry(azookey::host::LearningDataStore::Typo,
                                        listed.entries.front().id),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  EXPECT_EQ(SavedTypoPairs(typo_path), 2u);
  EXPECT_EQ(engine->ResetLearningStore(azookey::host::LearningDataStore::Typo),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_TRUE(typo.ReadingPairs().empty());
  EXPECT_EQ(SavedTypoPairs(typo_path), 0u);
  EXPECT_TRUE(typo.writes_suspended());
}

// main.cpp suspends learning before it hands the store over, so a store attached
// while the Host's secure setting is on starts suspended (section 12.12.2).
TEST(EngineTypoCorrectionTest, ASuspensionSetBeforeTheStoreIsAttachedAppliesToIt) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_interval_sec = 3600;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoWritesSuspended(true);
  engine->SetTypoStore(&typo);
  EXPECT_TRUE(typo.writes_suspended());
  EXPECT_FALSE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_TRUE(typo.ReadingPairs().empty());
  EXPECT_EQ(SavedTypoPairs(typo_path), 0u);
}

namespace {

// Use the wall clock so import's retention limits keep the exported pair.
void ExportAndResetTypoForImport(azookey::host::InferenceEngine& engine,
                                 const std::filesystem::path& archive) {
  const std::vector<azookey::host::LearningDataStore> selected{
      azookey::host::LearningDataStore::Typo};
  engine.SetBackupCrypto(&azookey::learning::test::Crypto());
  ASSERT_TRUE(engine.ObserveTypo("こんちには", "こんにちは", WallClockEpochSecForTest()));
  ASSERT_EQ(engine.ExportLearningData(selected, archive, true, {}).error,
            azookey::host::BackupError::None);
  ASSERT_EQ(engine.ResetLearningStore(azookey::host::LearningDataStore::Typo),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
}

}  // namespace

TEST(EngineTypoCorrectionTest, AnImportWhileSuspendedIsSavedAndReturnsSuccess) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_interval_sec = 3600;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  const auto archive = temp.File("typo.zip");
  ASSERT_NO_FATAL_FAILURE(ExportAndResetTypoForImport(*engine, archive));
  ASSERT_EQ(SavedTypoPairs(typo_path), 0u);

  engine->SetTypoWritesSuspended(true);
  const auto imported =
      engine->ImportLearningData({azookey::host::LearningDataStore::Typo}, archive,
                                 azookey::learning::ImportConflictPolicy::Merge);
  EXPECT_EQ(imported.error, azookey::host::BackupError::None);
  EXPECT_EQ(SavedTypoPairs(typo_path), 1u);
  engine.reset();
  EXPECT_EQ(SavedTypoPairs(typo_path), 1u);
}

TEST(EngineTypoCorrectionTest, TheFlushWorkerRetriesAFailedImportSaveWhileSuspended) {
  ScopedTempDirectory temp;
  BlockingLearningSaveCrypto crypto;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &crypto);
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_interval_sec = 1;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  const auto archive = temp.File("typo.zip");
  ASSERT_NO_FATAL_FAILURE(ExportAndResetTypoForImport(*engine, archive));
  ASSERT_EQ(SavedTypoPairs(typo_path, crypto), 0u);

  const auto saved_file = azookey::learning::EncryptedPathFor(typo.paths().v2_store);
  std::error_code ec;
  const auto before = std::filesystem::last_write_time(saved_file, ec);
  ASSERT_FALSE(ec);
  engine->SetTypoWritesSuspended(true);
  // Fail the import's first save. The worker can encrypt on the next attempt.
  crypto.Arm(true);
  crypto.Release();
  const auto imported =
      engine->ImportLearningData({azookey::host::LearningDataStore::Typo}, archive,
                                 azookey::learning::ImportConflictPolicy::Merge);
  ASSERT_EQ(imported.error, azookey::host::BackupError::Io);
  ASSERT_TRUE(
      WaitForReplacedTypoStore(typo_path, saved_file, before, std::chrono::seconds(30), crypto));
  EXPECT_EQ(SavedTypoPairs(typo_path, crypto), 1u);
}

TEST(EngineTypoCorrectionTest, WithIntervalZeroTheLiftDoesNotRetryAFailedImportSave) {
  ScopedTempDirectory temp;
  BlockingLearningSaveCrypto crypto;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &crypto);
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_interval_sec = 0;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  const auto archive = temp.File("typo.zip");
  ASSERT_NO_FATAL_FAILURE(ExportAndResetTypoForImport(*engine, archive));
  engine->SetTypoWritesSuspended(true);
  crypto.Arm(true);
  crypto.Release();
  const auto imported =
      engine->ImportLearningData({azookey::host::LearningDataStore::Typo}, archive,
                                 azookey::learning::ImportConflictPolicy::Merge);
  ASSERT_EQ(imported.error, azookey::host::BackupError::Io);
  EXPECT_TRUE(crypto.WaitUntilEntered(std::chrono::milliseconds(0)));
  ASSERT_EQ(SavedTypoPairs(typo_path, crypto), 0u);

  engine->SetTypoWritesSuspended(false);
  EXPECT_EQ(SavedTypoPairs(typo_path, crypto), 0u);
  EXPECT_TRUE(engine->FlushLearningStore());
  EXPECT_EQ(SavedTypoPairs(typo_path, crypto), 1u);
}

TEST(EngineTypoCorrectionTest, ShuttingDownWhileSuspendedKeepsTheUnsavedObservations) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 3600;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  ASSERT_TRUE(engine->ObserveTypo("ありがおう", "ありがとう", kNowBase));
  ASSERT_EQ(SavedTypoPairs(typo_path), 1u);

  engine->SetTypoWritesSuspended(true);
  engine.reset();
  EXPECT_EQ(SavedTypoPairs(typo_path), 2u);
}

// learning-data-management-spec section 11: the model load boundary saves the
// typo store's unsaved observations, as it does the learning store's.
TEST(EngineTypoCorrectionTest, TheModelLoadBoundarySavesUnsavedObservations) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.learning_flush_every_n = 100;
  cfg.learning_flush_interval_sec = 3600;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  ASSERT_TRUE(engine->ObserveTypo("ありがおう", "ありがとう", kNowBase));
  ASSERT_EQ(SavedTypoPairs(typo_path), 1u);

  engine->SetTypoWritesSuspended(true);
  EXPECT_TRUE(engine->LoadModelWithResult().ok);
  EXPECT_EQ(SavedTypoPairs(typo_path), 2u);
}

// A store that could not be loaded stops saving until the Host restarts
// (typo-correction-learning-spec section 12.8). Its observations stay in
// memory, and the refused saves are neither retried nor warned about each time.
TEST(EngineTypoCorrectionTest, ABlockedStoreLearnsInMemoryWithoutSaveWarnings) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto typo_path = temp.File("typo.tsv");
  {
    // A v1 store that cannot be decrypted blocks the load.
    std::ofstream out(azookey::learning::EncryptedPathFor(typo_path), std::ios::binary);
    out << "not a ciphertext";
  }
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::Blocked);

  const auto log_path = temp.File("host.log");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.typo_min_count = 1;
  cfg.learning_flush_interval_sec = 3600;
  auto engine = std::make_unique<azookey::host::InferenceEngine>(
      MakeConverterWithDictionary({{"こんにちは", "今日は"}}), &store, cfg, &logger);
  engine->SetTypoStore(&typo);

  EXPECT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  auto applied = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_TRUE(HasCandidateMarked(applied.candidates, "typo-correction"));
  EXPECT_FALSE(engine->FlushLearningStore());
  engine.reset();

  std::ifstream stream(log_path);
  for (std::string line; std::getline(stream, line);) {
    EXPECT_EQ(line.find("typo_store_save_failed"), std::string::npos) << line;
  }
}

// typo-correction-learning-spec section 12.6: rank applies a v1 pair as suggest
// does, and aggressive, with the v1 auto_replace read as it, replaces the reading.
TEST(EngineTypoCorrectionTest, RankSuggestsAndAggressiveReplacesWithAV1Pair) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(temp.File("typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_min_count = 1;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"こんにちは", "今日は"}}), store, cfg);
  engine->SetTypoStore(&typo);
  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));

  const auto ranked = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
  EXPECT_TRUE(ranked.corrected_reading.empty());
  ASSERT_FALSE(ranked.candidates.empty());
  EXPECT_EQ(ranked.candidates.front().debug_info, "typo-correction");
  EXPECT_EQ(ranked.candidates.front().reading, "こんにちは");

  for (const std::string mode : {"aggressive", "auto_replace"}) {
    SCOPED_TRACE(mode);
    cfg.typo_correction_mode = mode;
    engine->ApplyConfig(cfg);
    const auto replaced = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
    EXPECT_EQ(replaced.corrected_reading, "こんにちは");
    EXPECT_FALSE(HasCandidateMarked(replaced.candidates, "typo-correction"));
  }
}

// Section 12.12.2: while privacy_mode_secure suspends the writes, no mode applies
// a v1 pair, in the candidate window or in live conversion.
TEST(EngineTypoCorrectionTest, TheSecureSuspensionStopsTheV1Correction) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(temp.File("typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  azookey::host::EngineConfig cfg;
  cfg.typo_min_count = 1;
  cfg.learning_flush_interval_sec = 3600;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"こんにちは", "今日は"}}), store, cfg);
  engine->SetTypoStore(&typo);
  ASSERT_TRUE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));

  engine->SetTypoWritesSuspended(true);
  for (const std::string mode : {"suggest", "rank", "aggressive"}) {
    SCOPED_TRACE(mode);
    cfg.typo_correction_mode = mode;
    engine->ApplyConfig(cfg);
    const auto secure = engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr);
    EXPECT_TRUE(secure.corrected_reading.empty());
    EXPECT_FALSE(HasCandidateMarked(secure.candidates, "typo-correction"));
    const auto live = engine->QueryLiveConversion("こんちには", "", kNowBase, nullptr);
    ASSERT_TRUE(live.has_value());
    EXPECT_NE(live->surface, "今日は");
  }

  engine->SetTypoWritesSuspended(false);
  EXPECT_EQ(engine->QueryCandidatesEx("こんちには", "", kNowBase, nullptr).corrected_reading,
            "こんにちは");
  const auto live = engine->QueryLiveConversion("こんちには", "", kNowBase, nullptr);
  ASSERT_TRUE(live.has_value());
  EXPECT_EQ(live->surface, "今日は");
}

// Section 12.5: no candidate or r1 <= 0 is weak, and so is no dictionary hit; otherwise only a
// top2 within G_GAP of top1 activates.
TEST(TypoCorrectionPolicyTest, ActivationFollowsTheTypedReadingsCandidates) {
  using azookey::host::TypoCorrectionActivates;
  EXPECT_TRUE(TypoCorrectionActivates({}));
  EXPECT_TRUE(TypoCorrectionActivates({-1.0, 0.5, 1.0}));
  EXPECT_TRUE(TypoCorrectionActivates({2.0, 1.0, 0.0}));
  EXPECT_TRUE(TypoCorrectionActivates({2.0, 1.8, 1.0}));
  EXPECT_FALSE(TypoCorrectionActivates({2.0, 1.0, 1.0}));
  EXPECT_FALSE(TypoCorrectionActivates({2.0, std::nullopt, 1.0}));
}

// Sections 12.5 and 12.10: a dictionary score over that of a Sudachi word of the highest
// frequency, clamped to [0, 1], and 0 for a score that is not finite.
TEST(TypoCorrectionPolicyTest, DictionaryHitScoreScalesTheDictionaryScore) {
  using azookey::host::kTypoDictionaryFullScore;
  using azookey::host::TypoDictionaryHitScore;
  EXPECT_DOUBLE_EQ(TypoDictionaryHitScore(kTypoDictionaryFullScore), 1.0);
  EXPECT_DOUBLE_EQ(TypoDictionaryHitScore(kTypoDictionaryFullScore / 2), 0.5);
  EXPECT_DOUBLE_EQ(TypoDictionaryHitScore(2.0), 1.0);
  EXPECT_DOUBLE_EQ(TypoDictionaryHitScore(-0.3), 0.0);
  EXPECT_DOUBLE_EQ(TypoDictionaryHitScore(std::numeric_limits<double>::quiet_NaN()), 0.0);
  EXPECT_DOUBLE_EQ(TypoDictionaryHitScore(std::numeric_limits<double>::infinity()), 0.0);
}

// Sections 12.10 and 12.11: only a pattern past the warm-up, never rejected on balance and
// confident enough leads, and only over a weak first candidate.
TEST(TypoCorrectionPolicyTest, OnlyAWarmedUpConfidentPatternMayLead) {
  using azookey::host::TypoHypothesisEvidence;
  const azookey::host::TypoGuards guards;
  TypoHypothesisEvidence general;
  general.reading_similarity = azookey::host::TypoReadingSimilarity(1, 3, 3);
  EXPECT_DOUBLE_EQ(general.reading_similarity, 1.0 - 1.0 / 3.0);
  EXPECT_DOUBLE_EQ(azookey::host::TypoReadingSimilarity(1, 3, 4), 0.75);
  EXPECT_FALSE(azookey::host::IsStrongTypoPattern(general, guards));
  EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(general, 0.0, guards));
  EXPECT_NEAR(azookey::host::TypoScore(general, 1.0, guards),
              0.5 * 2.0 / 3.0 - 0.40 * 0.15 - 0.50 * 0.20, 1e-9);

  auto strong = general;
  strong.confidence = 0.92;
  strong.pattern = azookey::host::TypoPatternHistory{3, 0};
  strong.reading_pair_accepted = true;
  EXPECT_TRUE(azookey::host::IsStrongTypoPattern(strong, guards));
  EXPECT_TRUE(azookey::host::TypoHypothesisMayLead(strong, 0.0, guards));
  EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(strong, 1.0, guards));
  EXPECT_NEAR(azookey::host::TypoScore(strong, 0.0, guards), 0.92 * 2.0 / 3.0, 1e-9);

  auto young = strong;
  young.pattern->accept_count = 2;
  EXPECT_FALSE(azookey::host::IsStrongTypoPattern(young, guards));
  EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(young, 0.0, guards));
  auto rejected = strong;
  rejected.pattern->reject_count = 4;
  EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(rejected, 0.0, guards));
  EXPECT_NEAR(azookey::host::TypoScore(rejected, 0.0, guards), 0.92 * 2.0 / 3.0 - 0.50, 1e-9);
  auto ranked_only = strong;
  ranked_only.confidence = 0.80;
  EXPECT_TRUE(azookey::host::IsStrongTypoPattern(ranked_only, guards));
  EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(ranked_only, 0.0, guards));
  // DEV-2406: a pattern also leads only for a reading pair the user has accepted.
  auto unaccepted_pair = strong;
  unaccepted_pair.reading_pair_accepted = false;
  EXPECT_TRUE(azookey::host::IsStrongTypoPattern(unaccepted_pair, guards));
  EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(unaccepted_pair, 0.0, guards));
  EXPECT_NEAR(azookey::host::TypoScore(unaccepted_pair, 0.0, guards),
              azookey::host::TypoScore(strong, 0.0, guards), 1e-12);
}

// Section 12.11 (DEV-2406): a reading pair counts as accepted from one accept on, unless its
// rejects outnumber its accepts, whatever patterns its events went to.
TEST(TypoCorrectionPolicyTest, AReadingPairIsAcceptedWhenItsAcceptsAreNotOutnumbered) {
  using azookey::host::TypoReadingPairAccepted;
  EXPECT_FALSE(TypoReadingPairAccepted(0, 0));
  EXPECT_TRUE(TypoReadingPairAccepted(1, 0));
  EXPECT_TRUE(TypoReadingPairAccepted(1, 1));
  EXPECT_FALSE(TypoReadingPairAccepted(1, 2));
  EXPECT_TRUE(TypoReadingPairAccepted(2, 1));
  EXPECT_FALSE(TypoReadingPairAccepted(0, 3));

  const azookey::host::TypoReadingPairHistory history({
      {"こうじしょう", "こうしょう", 2, 1},
      {"こんちには", "こんにちは", 1, 2},
      {"てんき", "でんき", 0, 1},
  });
  EXPECT_TRUE(history.Accepted("こうじしょう", "こうしょう"));
  EXPECT_FALSE(history.Accepted("こんちには", "こんにちは"));
  EXPECT_FALSE(history.Accepted("てんき", "でんき"));
  // A pair without events, and the reverse of a known pair, are not accepted.
  EXPECT_FALSE(history.Accepted("てんき", "てんぎ"));
  EXPECT_FALSE(history.Accepted("こうしょう", "こうじしょう"));
  const azookey::host::TypoReadingPairHistory empty(
      std::vector<azookey::learning::TypoEventReadingPair>{});
  EXPECT_FALSE(empty.Accepted("てんき", "でんき"));
}

// Sections 12.7 and 12.11: rank puts the words after the first candidate, best typo_score
// first and labelled; aggressive lets a word that may lead go first, unlabelled.
TEST(TypoCorrectionPolicyTest, PlacementFollowsTheModeAndSkipsShownSurfaces) {
  using azookey::host::TypoCorrectionMode;
  const auto make = [](const char* surface, const char* reading, double score) {
    azookey::core::Candidate c;
    c.surface = surface;
    c.reading = reading;
    c.score = score;
    return c;
  };
  const std::vector<azookey::core::Candidate> converted = {make("天気", "てんき", 3.0),
                                                           make("転機", "てんき", 2.0)};
  azookey::host::TypoHypothesisEvidence general;
  general.reading_similarity = 2.0 / 3.0;
  auto strong = general;
  strong.confidence = 0.92;
  strong.pattern = azookey::host::TypoPatternHistory{3, 0};
  strong.reading_pair_accepted = true;
  const std::vector<azookey::host::TypoHypothesisWord> words = {
      {make("電気", "でんき", 1.0), general},
      {make("転機", "てんぎ", 1.0), general},
      {make("転義", "てんぎ", 1.0), general},
      {make("伝記", "でんき", 1.0), strong}};
  const auto surfaces = [](const std::vector<azookey::core::Candidate>& candidates) {
    std::vector<std::string> out;
    for (const auto& c : candidates) out.push_back(c.surface);
    return out;
  };
  const azookey::host::TypoGuards guards;

  auto ranked = converted;
  azookey::host::PlaceTypoHypothesisWords(ranked, words, TypoCorrectionMode::Rank, 0.0, guards, 3);
  EXPECT_EQ(surfaces(ranked), (std::vector<std::string>{"天気", "伝記", "電気", "転義", "転機"}));
  // The strong pattern's word shows as a normal candidate (section 12.7).
  EXPECT_TRUE(ranked[1].description.empty());
  for (size_t i = 2; i <= 3; ++i)
    EXPECT_EQ(ranked[i].description, "もしかして: " + ranked[i].reading);
  for (size_t i = 1; i <= 3; ++i) EXPECT_DOUBLE_EQ(ranked[i].score, 3.0);
  auto one = converted;
  azookey::host::PlaceTypoHypothesisWords(one, words, TypoCorrectionMode::Rank, 0.0, guards, 1);
  EXPECT_EQ(surfaces(one), (std::vector<std::string>{"天気", "伝記", "転機"}));

  auto led = converted;
  azookey::host::PlaceTypoHypothesisWords(led, words, TypoCorrectionMode::Aggressive, 0.0, guards,
                                          3);
  EXPECT_EQ(surfaces(led), (std::vector<std::string>{"伝記", "天気", "電気", "転義", "転機"}));
  EXPECT_TRUE(led[0].description.empty());
  EXPECT_DOUBLE_EQ(led[0].score, 3.0);
  // A strong first candidate keeps its place under aggressive too.
  auto held = converted;
  azookey::host::PlaceTypoHypothesisWords(held, words, TypoCorrectionMode::Aggressive, 1.0, guards,
                                          3);
  EXPECT_EQ(surfaces(held).front(), "天気");

  for (const auto mode : {TypoCorrectionMode::Off, TypoCorrectionMode::Suggest}) {
    auto unchanged = converted;
    azookey::host::PlaceTypoHypothesisWords(unchanged, words, mode, 0.0, guards, 3);
    EXPECT_EQ(surfaces(unchanged), surfaces(converted));
  }
  std::vector<azookey::core::Candidate> none;
  azookey::host::PlaceTypoHypothesisWords(none, words, TypoCorrectionMode::Rank, 0.0, guards, 3);
  EXPECT_EQ(surfaces(none), (std::vector<std::string>{"伝記", "電気", "転機"}));
}

// Section 12.16 (DEV-2235): the placement names the frame's first word, the word the
// reconversion reads. It follows the first candidate and a lead, and without a first candidate
// it is the front (after a lead). A lead alone, or no word placed, makes no frame.
TEST(TypoCorrectionPolicyTest, PlacementReturnsWhereTheFrameStarts) {
  using azookey::host::TypoCorrectionMode;
  azookey::host::TypoHypothesisEvidence general;
  general.reading_similarity = 2.0 / 3.0;
  auto strong = general;
  strong.confidence = 0.92;
  strong.pattern = azookey::host::TypoPatternHistory{3, 0};
  strong.reading_pair_accepted = true;
  const std::vector<azookey::host::TypoHypothesisWord> words = {{{"電気", "でんき", 1.0}, general},
                                                                {{"伝記", "でんき", 1.0}, strong}};
  const std::vector<azookey::core::Candidate> converted = {{"天気", "てんき", 3.0}};
  const azookey::host::TypoGuards guards;
  const auto place = [&](std::vector<azookey::core::Candidate> candidates, TypoCorrectionMode mode,
                         size_t max_words, bool suggestions_only = false) {
    return azookey::host::PlaceTypoHypothesisWords(candidates, words, mode, 0.0, guards, max_words,
                                                   suggestions_only);
  };
  EXPECT_EQ(place(converted, TypoCorrectionMode::Rank, 2), std::optional<size_t>(1));
  EXPECT_EQ(place(converted, TypoCorrectionMode::Aggressive, 2), std::optional<size_t>(2));
  EXPECT_EQ(place({}, TypoCorrectionMode::Rank, 2), std::optional<size_t>(0));
  EXPECT_EQ(place({}, TypoCorrectionMode::Aggressive, 2), std::optional<size_t>(1));
  // 伝記 leads and fills the one place: no frame.
  EXPECT_EQ(place({}, TypoCorrectionMode::Aggressive, 1), std::nullopt);
  EXPECT_EQ(place(converted, TypoCorrectionMode::Suggest, 2), std::nullopt);
  EXPECT_EQ(place({}, TypoCorrectionMode::Aggressive, 2, true), std::nullopt);
  EXPECT_EQ(place(converted, TypoCorrectionMode::Aggressive, 2, true), std::optional<size_t>(1));
}

// neural-reranker-nll-spec section B13 (DEV-2308): a given order replaces the typo_score order,
// and the typo_score order given back (the plan's) places what no order places.
TEST(TypoCorrectionPolicyTest, PlacementFollowsAGivenOrder) {
  using azookey::host::TypoCorrectionMode;
  azookey::host::TypoHypothesisEvidence low;
  low.reading_similarity = 0.5;
  auto high = low;
  high.reading_similarity = 0.9;
  const std::vector<azookey::host::TypoHypothesisWord> words = {{{"電気", "でんき", 1.0}, low},
                                                                {{"伝記", "でんき", 1.0}, high},
                                                                {{"転義", "てんぎ", 1.0}, low}};
  const std::vector<azookey::core::Candidate> converted = {{"天気", "てんき", 3.0}};
  const azookey::host::TypoGuards guards;
  const auto surfaces = [&](const std::vector<size_t>* order, size_t max_words) {
    auto candidates = converted;
    azookey::host::PlaceTypoHypothesisWords(candidates, words, TypoCorrectionMode::Rank, 0.0,
                                            guards, max_words, false, nullptr, order);
    std::vector<std::string> out;
    for (const auto& c : candidates) out.push_back(c.surface);
    return out;
  };
  EXPECT_EQ(surfaces(nullptr, 2), (std::vector<std::string>{"天気", "伝記", "電気"}));
  const auto plan = azookey::host::PlanTypoHypothesisNll(converted, words, TypoCorrectionMode::Rank,
                                                         0.0, guards, 2, false, 8);
  EXPECT_EQ(plan.order, (std::vector<size_t>{1, 0, 2}));
  EXPECT_EQ(surfaces(&plan.order, 2), surfaces(nullptr, 2));
  const std::vector<size_t> given = {2, 0, 1};
  EXPECT_EQ(surfaces(&given, 2), (std::vector<std::string>{"天気", "転義", "電気"}));
  // An index out of range or given twice is skipped.
  const std::vector<size_t> odd = {7, 2, 2, 1};
  EXPECT_EQ(surfaces(&odd, 3), (std::vector<std::string>{"天気", "転義", "伝記"}));
}

// Section B13: the plan keeps the lead of the typo_score order out of the targets, skips shown
// surfaces and repeats, keeps a word that may lead out when none leads, and cuts at top_n; the
// reordering puts a lower NLL first and a non-finite one last.
TEST(TypoCorrectionPolicyTest, TheNllPlanKeepsTheLeadAndCutsAtTopN) {
  using azookey::host::TypoCorrectionMode;
  azookey::host::TypoHypothesisEvidence general;
  general.reading_similarity = 0.5;
  auto strong = general;
  strong.confidence = 0.92;
  strong.reading_similarity = 0.9;
  strong.pattern = azookey::host::TypoPatternHistory{3, 0};
  strong.reading_pair_accepted = true;
  const std::vector<azookey::host::TypoHypothesisWord> words = {
      {{"電気", "でんき", 1.0}, general},   // 0
      {{"伝記", "でんき", 1.0}, strong},    // 1: may lead, best typo_score
      {{"天気", "てんぎ", 1.0}, general},   // 2: shown
      {{"電気", "てんぎ", 1.0}, general},   // 3: repeats 0's surface
      {{"転義", "てんぎ", 1.0}, general},   // 4
      {{"店期", "てんぎ", 1.0}, general}};  // 5
  const std::vector<azookey::core::Candidate> converted = {{"天気", "てんき", 3.0}};
  const azookey::host::TypoGuards guards;

  const auto led = azookey::host::PlanTypoHypothesisNll(
      converted, words, TypoCorrectionMode::Aggressive, 0.0, guards, 3, false, 2);
  EXPECT_EQ(led.lead, std::optional<size_t>(1));
  EXPECT_EQ(led.eligible, (std::vector<size_t>{0, 4, 5}));
  EXPECT_EQ(led.targets, (std::vector<size_t>{0, 4}));
  const auto reordered =
      azookey::host::ReorderTypoHypothesisTargets(led, std::vector<double>{2.0, 1.0});
  ASSERT_TRUE(reordered.has_value());
  EXPECT_EQ(*reordered, (std::vector<size_t>{4, 0}));
  EXPECT_EQ(azookey::host::TypoHypothesisNllOrder(led, *reordered),
            (std::vector<size_t>{1, 4, 0, 2, 3, 5}));
  // The lead stays first under the reordered order.
  auto candidates = converted;
  const auto order = azookey::host::TypoHypothesisNllOrder(led, *reordered);
  azookey::host::PlaceTypoHypothesisWords(candidates, words, TypoCorrectionMode::Aggressive, 0.0,
                                          guards, 3, false, nullptr, &order);
  std::vector<std::string> surfaces;
  for (const auto& c : candidates) surfaces.push_back(c.surface);
  EXPECT_EQ(surfaces, (std::vector<std::string>{"伝記", "天気", "転義", "電気"}));

  // Under rank no word leads; a word that may lead is an ordinary target.
  const auto ranked = azookey::host::PlanTypoHypothesisNll(
      converted, words, TypoCorrectionMode::Rank, 0.0, guards, 3, false, 8);
  EXPECT_EQ(ranked.lead, std::nullopt);
  EXPECT_EQ(ranked.targets, (std::vector<size_t>{1, 0, 4, 5}));
  // Under aggressive with the frame full before the word that may lead, none leads, and that
  // word is kept out so a reordering cannot make it lead.
  auto weak_first = words;
  weak_first[0].evidence.reading_similarity = 1.0;
  weak_first[1].evidence.confidence = 0.5;
  weak_first[1].evidence.reading_similarity = 0.1;
  weak_first[1].evidence.pattern.reset();
  weak_first[5].evidence = strong;
  weak_first[5].evidence.reading_similarity = 0.2;
  const auto unled = azookey::host::PlanTypoHypothesisNll(
      converted, weak_first, TypoCorrectionMode::Aggressive, 0.0, guards, 1, false, 8);
  EXPECT_EQ(unled.lead, std::nullopt);
  EXPECT_EQ(std::count(unled.targets.begin(), unled.targets.end(), size_t{5}), 0);

  EXPECT_EQ(azookey::host::ReorderTypoHypothesisTargets(
                led, std::vector<double>{std::numeric_limits<double>::quiet_NaN(), 1.0}),
            std::optional<std::vector<size_t>>(std::vector<size_t>{4, 0}));
  EXPECT_EQ(azookey::host::ReorderTypoHypothesisTargets(
                led, std::vector<double>{std::numeric_limits<double>::infinity(),
                                         std::numeric_limits<double>::quiet_NaN()}),
            std::nullopt);
  EXPECT_EQ(azookey::host::ReorderTypoHypothesisTargets(led, std::vector<double>{1.0}),
            std::nullopt);
  // Off and suggest place nothing, so nothing is planned.
  EXPECT_TRUE(azookey::host::PlanTypoHypothesisNll(converted, words, TypoCorrectionMode::Suggest,
                                                   0.0, guards, 3, false, 8)
                  .targets.empty());
}

TEST(TypoCorrectionPolicyTest, SuggestionsOnlyRequiresAnAnchorAndLabelsEveryWord) {
  const azookey::host::TypoGuards guards;
  azookey::host::TypoHypothesisEvidence strong;
  strong.confidence = 0.92;
  strong.pattern = azookey::host::TypoPatternHistory{3, 0};
  strong.reading_pair_accepted = true;
  strong.reading_similarity = 2.0 / 3.0;
  ASSERT_TRUE(azookey::host::TypoHypothesisMayLead(strong, 0.0, guards));
  const std::vector<azookey::host::TypoHypothesisWord> words = {{{"電気", "でんき", 1.0}, strong},
                                                                {{"転義", "てんぎ", 1.0}, {}}};
  const auto mode = azookey::host::TypoCorrectionMode::Aggressive;
  const bool suggestions_only = true;
  std::vector<azookey::core::Candidate> empty;
  azookey::host::PlaceTypoHypothesisWords(empty, words, mode, 0.0, guards, words.size(),
                                          suggestions_only);
  EXPECT_TRUE(empty.empty());

  std::vector<azookey::core::Candidate> converted = {{"天気", "てんき", 3.0}};
  azookey::host::PlaceTypoHypothesisWords(converted, words, mode, 0.0, guards, words.size(),
                                          suggestions_only);
  ASSERT_EQ(converted.size(), 3u);
  EXPECT_EQ(converted[0].surface, "天気");
  EXPECT_EQ(converted[1].surface, "電気");
  EXPECT_EQ(converted[1].description, "もしかして: でんき");
  EXPECT_EQ(converted[2].surface, "転義");
  EXPECT_EQ(converted[2].description, "もしかして: てんぎ");
}

// The engine of the M55 rank / aggressive tests: てんき converts to 天気 and has no dictionary
// word, and the user dictionary holds the words of two of its section 12.4 reading hypotheses.
struct TypoHypothesisEngine {
  explicit TypoHypothesisEngine(
      const azookey::host::EngineConfig& cfg,
      const std::vector<std::pair<std::string, std::string>>& converter_words = {{"てんき",
                                                                                  "天気"}},
      const azookey::learning::ByteCrypto& typo_crypto = azookey::learning::test::Crypto(),
      azookey::learning::TypoLearningLimits typo_limits = {})
      : TypoHypothesisEngine(cfg, MakeConverterWithDictionary(converter_words), typo_crypto,
                             typo_limits) {}
  TypoHypothesisEngine(
      const azookey::host::EngineConfig& cfg, std::unique_ptr<azookey::core::IConverter> converter,
      const azookey::learning::ByteCrypto& typo_crypto = azookey::learning::test::Crypto(),
      azookey::learning::TypoLearningLimits typo_limits = {})
      : store(temp.File("learning.tsv"), &azookey::learning::test::Crypto()),
        typo(temp.File("typo.tsv"), &typo_crypto, typo_limits),
        dictionary(temp.File("user.json"), &azookey::learning::test::Crypto()),
        engine(MakeEngineWithConverter(std::move(converter), store, cfg)) {
    EXPECT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);
    EXPECT_TRUE(dictionary.Load());
    engine->SetUserDictionary(&dictionary);
    engine->SetTypoStore(&typo);
    for (const auto& [word, ruby] : {std::pair{"電気", "でんき"}, std::pair{"転義", "てんぎ"}}) {
      azookey::learning::UserWord user_word;
      user_word.word = word;
      user_word.ruby = ruby;
      EXPECT_TRUE(engine->AddUserWord(user_word));
    }
  }

  // The surfaces labelled as section 12.7 suggestions, in order.
  std::vector<std::string> Suggested(const std::string& kana,
                                     const azookey::host::MixedConversionOptions* mixed = nullptr,
                                     bool live = false) {
    const auto result =
        engine->QueryCandidatesEx(kana, "", kNowBase, nullptr, 0, live, nullptr, nullptr, mixed);
    EXPECT_TRUE(result.corrected_reading.empty());
    std::vector<std::string> out;
    for (const auto& c : result.candidates)
      if (c.debug_info == "typo-correction") out.push_back(c.surface);
    return out;
  }

  ScopedTempDirectory temp;
  azookey::learning::LearningStore store;
  azookey::learning::TypoLearningStore typo;
  azookey::learning::UserDictionary dictionary;
  std::unique_ptr<azookey::host::InferenceEngine> engine;
};

// Sections 12.4.4 and 12.7 (DEV-2149 decisions 4 and 5): rank and aggressive put the dictionary
// word of each reading hypothesis right after the first candidate, with its own reading and the
// "もしかして" label; suggest and off convert as v1 does.
TEST(EngineTypoCorrectionTest, RankAndAggressivePutHypothesisWordsAfterTheFirstCandidate) {
  azookey::host::EngineConfig cfg;
  for (const std::string mode : {"rank", "aggressive"}) {
    SCOPED_TRACE(mode);
    cfg.typo_correction_mode = mode;
    TypoHypothesisEngine f(cfg);
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    EXPECT_TRUE(result.corrected_reading.empty());
    ASSERT_GE(result.candidates.size(), 3u);
    EXPECT_EQ(result.candidates[0].surface, "天気");
    std::vector<std::string> readings;
    for (size_t i = 1; i <= 2; ++i) {
      const auto& word = result.candidates[i];
      EXPECT_EQ(word.debug_info, "typo-correction");
      EXPECT_EQ(word.description, "もしかして: " + word.reading);
      EXPECT_EQ(word.surface, word.reading == "でんき" ? "電気" : "転義");
      readings.push_back(word.reading);
    }
    std::sort(readings.begin(), readings.end());
    EXPECT_EQ(readings, (std::vector<std::string>{"てんぎ", "でんき"}));
  }
  for (const std::string mode : {"off", "suggest"}) {
    SCOPED_TRACE(mode);
    cfg.typo_correction_mode = mode;
    TypoHypothesisEngine f(cfg);
    EXPECT_TRUE(f.Suggested("てんき").empty());
  }
}

// maxReadingHypotheses bounds the words, and the section 12.16 limits on the reading and on
// raw_keys leave longer input to the v1 pairs alone.
TEST(EngineTypoCorrectionTest, HypothesisWordsKeepToTheConfiguredLimits) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_max_reading_hypotheses = 1;
  {
    TypoHypothesisEngine f(cfg);
    EXPECT_EQ(f.Suggested("てんき").size(), 1u);
  }
  cfg.typo_max_reading_hypotheses = 3;
  cfg.typo_hypothesis_max_reading = 2;
  {
    TypoHypothesisEngine f(cfg);
    EXPECT_TRUE(f.Suggested("てんき").empty());
  }
  cfg.typo_hypothesis_max_reading = 10;
  cfg.typo_hypothesis_max_keys = 5;
  TypoHypothesisEngine f(cfg);
  azookey::host::MixedConversionOptions keys;
  keys.raw_keys = "tenki";
  EXPECT_EQ(f.Suggested("てんき", &keys).size(), 2u);
  keys.raw_keys = "tennki";
  EXPECT_TRUE(f.Suggested("てんき", &keys).empty());
}

// Section 12.12.2: privacy_mode_secure and a secure request (typo_correction false) make no
// hypothesis; nor do live conversion, which shows the first candidate alone, or an engine
// without a typo store.
TEST(EngineTypoCorrectionTest, SecureLiveAndStorelessQueriesMakeNoHypotheses) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.learning_flush_interval_sec = 3600;
  TypoHypothesisEngine f(cfg);
  ASSERT_EQ(f.Suggested("てんき").size(), 2u);

  f.engine->SetTypoWritesSuspended(true);
  EXPECT_TRUE(f.Suggested("てんき").empty());
  f.engine->SetTypoWritesSuspended(false);
  azookey::host::MixedConversionOptions secure;
  secure.typo_correction = false;
  EXPECT_TRUE(f.Suggested("てんき", &secure).empty());
  EXPECT_TRUE(f.Suggested("てんき", nullptr, true).empty());
  f.engine->SetTypoStore(nullptr);
  EXPECT_TRUE(f.Suggested("てんき").empty());
}

// The でんき hypothesis of てんき (section 12.4.2), whose edits the pattern tests learn.
std::optional<azookey::correction::ReadingHypothesis> DenkiHypothesis() {
  for (auto& hypothesis : azookey::correction::GenerateReadingHypotheses({"てんき", ""}))
    if (hypothesis.reading == "でんき" && hypothesis.typo_type) return hypothesis;
  return std::nullopt;
}

// DEV-2149 decision 7: rows that differ only in keyboard_layout count together under the lowest
// id, and the lookup returns every matching pattern, with a cost reduction only for a strong one.
TEST(TypoCorrectionPolicyTest, ThePatternIndexFindsWhatAHypothesisLearned) {
  const auto denki = DenkiHypothesis();
  ASSERT_TRUE(denki.has_value());
  const auto patterns = azookey::host::AbstractCorrectionEdits(denki->edits);
  ASSERT_TRUE(patterns.has_value());
  const std::string type(azookey::correction::TypoTypeName(*denki->typo_type));
  const auto row = [&](int64_t id, std::string layout, uint32_t accepts, uint32_t rejects,
                       uint64_t last_used) {
    azookey::learning::TypoPatternRecord record;
    record.id = id;
    record.observed_pattern = patterns->observed;
    record.intended_pattern = patterns->intended;
    record.typo_type = type;
    record.keyboard_layout = std::move(layout);
    record.accept_count = accepts;
    record.reject_count = rejects;
    record.last_used_at = last_used;
    return record;
  };

  const azookey::host::TypoPatternIndex merged(
      {row(5, "", 2, 1, kNowBase - 100), row(3, "auto", 1, 0, kNowBase)});
  const auto* found = merged.Find(type, *patterns);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(found->id, 3);
  EXPECT_EQ(found->accept_count, 3u);
  EXPECT_EQ(found->reject_count, 1u);
  EXPECT_EQ(found->last_used_at, kNowBase);
  EXPECT_EQ(merged.FindById("3"), found);
  EXPECT_EQ(merged.FindById("5"), nullptr);
  EXPECT_EQ(merged.max_accept_count(), 3u);
  EXPECT_EQ(merged.Find("extra_char", *patterns), nullptr);

  const azookey::host::TypoGuards guards;
  struct Case {
    uint32_t accepts;
    uint32_t rejects;
    bool strong;
  };
  for (const auto& c : {Case{3, 0, true}, Case{2, 0, false}, Case{3, 2, false}}) {
    SCOPED_TRACE(testing::Message() << c.accepts << " accepts, " << c.rejects << " rejects");
    const azookey::host::TypoPatternIndex index({row(7, "", c.accepts, c.rejects, kNowBase)});
    const azookey::host::TypoPatternLookup lookup(index, kNowBase, guards);
    const auto pattern = lookup.Find(*denki->typo_type, denki->edit_space, denki->edits);
    ASSERT_TRUE(pattern.has_value());
    const double confidence =
        azookey::learning::ComputeTypoConfidence(c.accepts, c.rejects, kNowBase, kNowBase, false);
    EXPECT_DOUBLE_EQ(pattern->confidence, confidence);
    EXPECT_EQ(pattern->pattern_id, "7");
    EXPECT_DOUBLE_EQ(pattern->cost_reduction,
                     c.strong ? azookey::host::kTypoPersonalCostReduction * confidence : 0.0);
    const auto history = lookup.History("7");
    ASSERT_TRUE(history.has_value());
    EXPECT_EQ(history->accept_count, c.accepts);
    EXPECT_EQ(history->reject_count, c.rejects);
    EXPECT_FALSE(
        lookup.Find(azookey::correction::TypoType::ExtraChar, denki->edit_space, denki->edits)
            .has_value());
    EXPECT_FALSE(lookup.History("8").has_value());
  }
}

// DEV-2429: the next version of an index or of a pair history holds the change, the one it came
// from stays as it was, and a change that does not fit what is held gives none.
TEST(TypoCorrectionPolicyTest, ALearningVersionRefusesAChangeItDoesNotHold) {
  const auto row = [](int64_t id, std::string type, std::string layout, uint32_t accepts) {
    azookey::learning::TypoPatternRecord record;
    record.id = id;
    record.observed_pattern = "i_sub_u";
    record.intended_pattern = "u_sub_i";
    record.typo_type = std::move(type);
    record.keyboard_layout = std::move(layout);
    record.accept_count = accepts;
    return record;
  };
  const azookey::host::TypoPatternPair patterns{"i_sub_u", "u_sub_i"};
  const azookey::host::TypoPatternIndex index({row(3, "adjacent_key", "", 4),
                                               row(5, "adjacent_key", "auto", 2),
                                               row(8, "extra_char", "", 1)});
  ASSERT_EQ(index.max_accept_count(), 6u);
  EXPECT_EQ(index.WithRow(row(3, "extra_char", "", 5)), nullptr);
  EXPECT_EQ(index.WithRow(row(8, "missing_char", "", 2)), nullptr);
  EXPECT_EQ(index.WithoutRows({5, 9}), nullptr);
  EXPECT_EQ(index.WithoutRows({5, 5}), nullptr);

  // The lowest id of a key leaves: the other row stands for the key, and the highest count drops.
  const auto without = index.WithoutRows({3});
  ASSERT_NE(without, nullptr);
  ASSERT_NE(without->Find("adjacent_key", patterns), nullptr);
  EXPECT_EQ(without->Find("adjacent_key", patterns)->id, 5);
  EXPECT_EQ(without->Find("adjacent_key", patterns)->accept_count, 2u);
  EXPECT_EQ(without->FindById("3"), nullptr);
  EXPECT_EQ(without->FindById("5"), without->Find("adjacent_key", patterns));
  EXPECT_EQ(without->max_accept_count(), 2u);
  const auto none = without->WithoutRows({5, 8});
  ASSERT_NE(none, nullptr);
  EXPECT_EQ(none->Find("adjacent_key", patterns), nullptr);
  EXPECT_EQ(none->max_accept_count(), 0u);
  EXPECT_EQ(index.Find("adjacent_key", patterns)->accept_count, 6u);
  EXPECT_EQ(index.max_accept_count(), 6u);

  constexpr auto kMax = (std::numeric_limits<uint32_t>::max)();
  const azookey::host::TypoReadingPairHistory history(
      {{"てんき", "でんき", 1, 2}, {"とうき", "どうき", kMax, 0}});
  EXPECT_EQ(history.With({}, {{"でんき", "てんき", 1, 0}}), nullptr);
  EXPECT_EQ(history.With({}, {{"てんき", "でんき", 1, 0}, {"てんき", "でんき", 1, 0}}), nullptr);
  EXPECT_EQ(history.With({}, {{"とうき", "どうき", 1, 0}}), nullptr);
  const auto next = history.With({{"とうき", "とおき", 0, 1}},
                                 {{"てんき", "でんき", 1, 0}, {"てんき", "でんき", 0, 1}});
  ASSERT_NE(next, nullptr);
  ASSERT_NE(next->Find("てんき", "でんき"), nullptr);
  EXPECT_EQ(next->Find("てんき", "でんき")->accept_count, 0u);
  EXPECT_EQ(next->Find("てんき", "でんき")->reject_count, 1u);
  ASSERT_NE(next->Find("とうき", "とおき"), nullptr);
  const auto emptied = next->With({}, {{"てんき", "でんき", 0, 1}});
  ASSERT_NE(emptied, nullptr);
  EXPECT_EQ(emptied->Find("てんき", "でんき"), nullptr);
  ASSERT_NE(history.Find("てんき", "でんき"), nullptr);
  EXPECT_EQ(history.Find("てんき", "でんき")->reject_count, 2u);
  EXPECT_EQ(history.Find("とうき", "とおき"), nullptr);

  const azookey::host::TypoPatternAppHistory apps(
      {{3, "a.exe", 2}, {5, "b.exe", 1}, {8, "a.exe", kMax}});
  EXPECT_EQ(apps.With({}, {{4, "a.exe", 1}}), nullptr);
  EXPECT_EQ(apps.With({}, {{3, "b.exe", 1}}), nullptr);
  EXPECT_EQ(apps.With({}, {{5, "b.exe", 1}, {5, "b.exe", 1}}), nullptr);
  EXPECT_EQ(apps.With({}, {{8, "a.exe", 1}}), nullptr);
  const auto moved = apps.With({{5, "a.exe", 1}}, {{3, "a.exe", 2}, {5, "b.exe", 1}});
  ASSERT_NE(moved, nullptr);
  EXPECT_EQ(moved->DominantApp({3}), std::nullopt);
  EXPECT_EQ(moved->DominantApp({5}), "a.exe");
  EXPECT_EQ(apps.DominantApp({3}), "a.exe");
  EXPECT_EQ(apps.DominantApp({5}), "b.exe");
}

// Section 12.9: the app bonus goes to the dominant app of the rows that count together, and what
// the hypothesis search reads never holds it.
TEST(TypoCorrectionPolicyTest, TheAppBonusFollowsTheDominantAppOfTheRowsThatCountTogether) {
  const auto denki = DenkiHypothesis();
  ASSERT_TRUE(denki.has_value());
  const auto patterns = azookey::host::AbstractCorrectionEdits(denki->edits);
  ASSERT_TRUE(patterns.has_value());
  const auto row = [&](int64_t id, std::string layout, uint32_t accepts) {
    azookey::learning::TypoPatternRecord record;
    record.id = id;
    record.observed_pattern = patterns->observed;
    record.intended_pattern = patterns->intended;
    record.typo_type = std::string(azookey::correction::TypoTypeName(*denki->typo_type));
    record.keyboard_layout = std::move(layout);
    record.accept_count = accepts;
    record.last_used_at = kNowBase;
    return record;
  };
  const azookey::host::TypoPatternIndex index({row(3, "auto", 3), row(5, "", 3)});
  // Alone, row 3 is a.exe's; with row 5 the pattern is b.exe's.
  const azookey::host::TypoPatternAppHistory apps(
      {{3, "a.exe", 2}, {3, "b.exe", 1}, {5, "b.exe", 2}});
  const azookey::host::TypoGuards guards;
  const auto confidence = [&](const azookey::host::TypoPatternAppHistory* history, const char* app,
                              const char* id = "3") {
    return azookey::host::TypoPatternLookup(index, kNowBase, guards, history, app)
        .AppConfidence(id);
  };
  EXPECT_EQ(confidence(&apps, "b.exe"),
            azookey::learning::ComputeTypoConfidence(6, 0, kNowBase, kNowBase, true));
  EXPECT_EQ(confidence(&apps, "a.exe"), std::nullopt);
  EXPECT_EQ(confidence(&apps, ""), std::nullopt);
  EXPECT_EQ(confidence(nullptr, "b.exe"), std::nullopt);
  EXPECT_EQ(confidence(&apps, "b.exe", "5"), std::nullopt);
  EXPECT_EQ(confidence(&apps, "b.exe", "general"), std::nullopt);
  const auto tied = apps.With({{5, "a.exe", 1}}, {});
  ASSERT_NE(tied, nullptr);
  for (const auto* app : {"a.exe", "b.exe"}) EXPECT_EQ(confidence(tied.get(), app), std::nullopt);

  const auto found = azookey::host::TypoPatternLookup(index, kNowBase, guards, &apps, "b.exe")
                         .Find(*denki->typo_type, denki->edit_space, denki->edits);
  const auto plain = azookey::host::TypoPatternLookup(index, kNowBase, guards)
                         .Find(*denki->typo_type, denki->edit_space, denki->edits);
  ASSERT_TRUE(found.has_value() && plain.has_value());
  EXPECT_EQ(found->confidence, plain->confidence);
  EXPECT_EQ(found->cost_reduction, plain->cost_reduction);
}

// Sections 12.9 and 12.11: the app bonus moves words within the frame. It takes no word over a
// threshold, changes no label, and neither gives nor changes the word that leads.
TEST(TypoCorrectionPolicyTest, TheAppBonusMovesOnlyTheOrderOfTheFrame) {
  using azookey::host::TypoCorrectionMode;
  const azookey::host::TypoGuards guards;
  azookey::host::TypoHypothesisEvidence learned;
  learned.pattern = azookey::host::TypoPatternHistory{8, 0};
  learned.reading_pair_accepted = true;
  learned.reading_similarity = 0.75;
  for (const double limit :
       {guards.min_confidence_for_ranking, guards.min_confidence_for_top_candidate}) {
    SCOPED_TRACE(limit);
    auto below = learned;
    below.confidence = std::nextafter(limit, 0.0);
    auto bonus = below;
    bonus.app_confidence = 0.95;
    EXPECT_EQ(azookey::host::IsStrongTypoPattern(bonus, guards),
              limit > guards.min_confidence_for_ranking);
    EXPECT_FALSE(azookey::host::TypoHypothesisMayLead(bonus, 0.0, guards));
    // Only the product reads the bonus, not the low confidence penalty.
    EXPECT_NEAR(
        azookey::host::TypoScore(bonus, 0.0, guards) - azookey::host::TypoScore(below, 0.0, guards),
        (0.95 - below.confidence) * bonus.dictionary_hit_score * 0.75, 1e-12);
  }

  const std::vector<azookey::core::Candidate> converted = {{"天気", "てんき", 3.0}};
  const auto place = [&](const std::vector<azookey::host::TypoHypothesisWord>& words,
                         TypoCorrectionMode mode, size_t max_words) {
    auto candidates = converted;
    azookey::host::PlaceTypoHypothesisWords(candidates, words, mode, 0.0, guards, max_words);
    return candidates;
  };
  // The word that may lead is out of a frame of one word; the bonus brings it in, not to the front.
  std::vector<azookey::host::TypoHypothesisWord> words = {{{"電気", "でんき", 1.0}, learned},
                                                          {{"転義", "てんぎ", 1.0}, learned}};
  words[0].evidence.confidence = 0.80;
  words[0].evidence.reading_similarity = 0.50;
  words[1].evidence.confidence = 0.91;
  words[1].evidence.reading_similarity = 0.435;
  ASSERT_TRUE(azookey::host::TypoHypothesisMayLead(words[1].evidence, 0.0, guards));
  auto placed = place(words, TypoCorrectionMode::Aggressive, 1);
  ASSERT_EQ(placed.size(), 2u);
  EXPECT_EQ(placed[1].surface, "電気");
  words[1].evidence.app_confidence = 0.95;
  placed = place(words, TypoCorrectionMode::Aggressive, 1);
  ASSERT_EQ(placed.size(), 2u);
  EXPECT_EQ(placed[0].surface, "天気");
  EXPECT_EQ(placed[1].surface, "転義");

  std::mt19937 random(2425);
  const auto unit = [&random] { return static_cast<double>(random() % 1000) / 1000.0; };
  size_t led = 0;
  size_t moved = 0;
  for (int round = 0; round < 2000 && !testing::Test::HasFailure(); ++round) {
    SCOPED_TRACE(round);
    std::vector<azookey::host::TypoHypothesisWord> with(5);
    for (size_t i = 0; i < with.size(); ++i) {
      with[i].candidate = {"語" + std::to_string(random() % 6), "よみ" + std::to_string(i), 1.0};
      auto& evidence = with[i].evidence;
      evidence = learned;
      evidence.confidence = 0.65 + 0.30 * unit();
      evidence.reading_similarity = 0.5 + 0.5 * unit();
      if (random() % 2 == 0) evidence.app_confidence = evidence.confidence + 0.05;
    }
    auto without = with;
    for (auto& word : without) word.evidence.app_confidence.reset();
    const size_t max_words = 1 + random() % 4;
    for (const auto mode : {TypoCorrectionMode::Rank, TypoCorrectionMode::Aggressive}) {
      const auto plan = azookey::host::PlanTypoHypothesisNll(converted, with, mode, 0.0, guards,
                                                             max_words, false, 8);
      EXPECT_EQ(plan.lead, azookey::host::PlanTypoHypothesisNll(converted, without, mode, 0.0,
                                                                guards, max_words, false, 8)
                               .lead);
      const auto actual = place(with, mode, max_words);
      const auto expected = place(without, mode, max_words);
      ASSERT_EQ(actual.size(), expected.size());
      EXPECT_EQ(actual[0].surface, expected[0].surface);
      EXPECT_EQ(actual[0].reading, plan.lead ? with[*plan.lead].candidate.reading : "てんき");
      if (plan.lead) ++led;
      // Section B13: with as many targets as the frame has words, NLL moves words inside the frame
      // and, without a lead, neither brings one in nor takes one out.
      const auto nll = azookey::host::PlanTypoHypothesisNll(converted, with, mode, 0.0, guards,
                                                            max_words, false, max_words);
      const auto order = azookey::host::TypoHypothesisNllOrder(
          nll, std::vector<size_t>(nll.targets.rbegin(), nll.targets.rend()));
      auto reordered = converted;
      azookey::host::PlaceTypoHypothesisWords(reordered, with, mode, 0.0, guards, max_words, false,
                                              nullptr, &order);
      EXPECT_EQ(reordered[0].reading, actual[0].reading);
      if (!plan.lead) {
        const auto readings = [](const std::vector<azookey::core::Candidate>& candidates) {
          std::multiset<std::string> out;
          for (const auto& c : candidates) out.insert(c.reading);
          return out;
        };
        EXPECT_EQ(readings(reordered), readings(actual));
      }
      for (size_t i = 0; i < actual.size(); ++i) {
        if (actual[i].reading != expected[i].reading) ++moved;
        const auto word = std::find_if(with.begin(), with.end(), [&](const auto& w) {
          return w.candidate.reading == actual[i].reading;
        });
        if (word == with.end()) continue;
        EXPECT_EQ(actual[i].description.empty(),
                  azookey::host::IsStrongTypoPattern(word->evidence, guards));
      }
    }
  }
  EXPECT_GT(led, 0u);
  EXPECT_GT(moved, 0u);
}

// Records `count` corrections of てんき's pattern to でんき with `outcome` in the fixture's store,
// under the reading pair given (the pair an aggressive lead reads, section 12.11).
void RecordDenkiPattern(TypoHypothesisEngine& f, uint32_t count,
                        const std::string& observed_reading, const std::string& corrected_reading,
                        azookey::learning::TypoPatternOutcome outcome,
                        uint64_t now_epoch_sec = kNowBase) {
  const auto denki = DenkiHypothesis();
  ASSERT_TRUE(denki.has_value());
  const auto patterns = azookey::host::AbstractCorrectionEdits(denki->edits);
  ASSERT_TRUE(patterns.has_value());
  azookey::learning::TypoPatternEvent event;
  event.observed_pattern = patterns->observed;
  event.intended_pattern = patterns->intended;
  event.typo_type = std::string(azookey::correction::TypoTypeName(*denki->typo_type));
  event.observed_reading = observed_reading;
  event.corrected_reading = corrected_reading;
  event.selected_surface = "電気";
  event.outcome = outcome;
  event.now_epoch_sec = now_epoch_sec;
  for (uint32_t i = 0; i < count; ++i) ASSERT_TRUE(f.typo.RecordPatternEvent(event).has_value());
  // Until DEV-2197 records the events through the engine, a store change rebuilds the index.
  f.engine->SetTypoStore(&f.typo);
}

// Records `accepts` accepted corrections of てんき to でんき (電気) in the fixture's store.
void LearnDenki(TypoHypothesisEngine& f, uint32_t accepts) {
  RecordDenkiPattern(f, accepts, "てんき", "でんき", azookey::learning::TypoPatternOutcome::Accept);
}

// Sections 12.7 and 12.11: a word of a strong pattern shows unlabelled, first in the frame under
// rank and first of all under aggressive once confident enough to lead (8 accepts); the word of
// a hypothesis without a pattern keeps the label.
TEST(EngineTypoCorrectionTest, AStrongPatternsWordShowsUnlabelledAndMayLead) {
  azookey::host::EngineConfig cfg;
  const auto query = [](TypoHypothesisEngine& f) {
    return f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
  };
  cfg.typo_correction_mode = "rank";
  {
    TypoHypothesisEngine f(cfg);
    LearnDenki(f, 3);
    const auto result = query(f);
    EXPECT_TRUE(result.corrected_reading.empty());
    ASSERT_GE(result.candidates.size(), 3u);
    EXPECT_EQ(result.candidates[0].surface, "天気");
    EXPECT_EQ(result.candidates[1].surface, "電気");
    EXPECT_EQ(result.candidates[1].debug_info, "typo-correction");
    EXPECT_TRUE(result.candidates[1].description.empty());
    EXPECT_EQ(result.candidates[2].surface, "転義");
    EXPECT_EQ(result.candidates[2].description, "もしかして: てんぎ");
  }
  cfg.typo_correction_mode = "aggressive";
  for (const uint32_t accepts : {3u, 8u}) {
    SCOPED_TRACE(accepts);
    // でんき converts to 電気, so the lead's reconversion (section 12.16) keeps it.
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}});
    LearnDenki(f, accepts);
    const auto result = query(f);
    // Not the v1 replacement: the conversion stays the reading as typed.
    EXPECT_TRUE(result.corrected_reading.empty());
    ASSERT_GE(result.candidates.size(), 2u);
    EXPECT_EQ(result.candidates[accepts == 8 ? 0 : 1].surface, "電気");
    EXPECT_EQ(result.candidates[accepts == 8 ? 1 : 0].surface, "天気");
    // Decision 4: the word that leads carries the corrected reading as its own.
    EXPECT_EQ(result.candidates[accepts == 8 ? 0 : 1].reading, "でんき");
  }
}

// Section 12.11 (DEV-2406): a confident pattern leads only for a typed reading and corrected
// reading the user has accepted (at least once, and no more rejects than accepts). The pattern's
// accepts under another reading pair leave its word first in the frame, unlabelled.
TEST(EngineTypoCorrectionTest, AnAggressiveLeadNeedsAnAcceptedReadingPair) {
  using azookey::learning::TypoPatternOutcome;
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  const auto surfaces = [](TypoHypothesisEngine& f) {
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    std::vector<std::string> out;
    for (const auto& c : result.candidates) out.push_back(c.surface);
    out.resize((std::min)(out.size(), size_t{2}));
    return out;
  };
  const std::vector<std::string> unled = {"天気", "電気"};
  const std::vector<std::string> led = {"電気", "天気"};
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}});
  // 16 accepts keep the pattern confident through the 2 rejects below (section 12.9).
  RecordDenkiPattern(f, 16, "とうき", "どうき", TypoPatternOutcome::Accept);
  EXPECT_EQ(surfaces(f), unled);
  EXPECT_EQ(f.Suggested("てんき").front(), "電気");
  RecordDenkiPattern(f, 2, "てんき", "でんき", TypoPatternOutcome::Reject);
  RecordDenkiPattern(f, 1, "てんき", "でんき", TypoPatternOutcome::Accept);
  // The pair's rejects outnumber its accept.
  EXPECT_EQ(surfaces(f), unled);
  RecordDenkiPattern(f, 1, "てんき", "でんき", TypoPatternOutcome::Accept);
  EXPECT_EQ(surfaces(f), led);
}

// Section 12.11 (DEV-2406): only aggressive reads the reading pair history. With the pair
// accepted, rank keeps 電気 first in the frame and converts the frame's head again (電機 before
// it), and suggest shows no hypothesis word.
TEST(EngineTypoCorrectionTest, AnAcceptedReadingPairLeavesRankAndSuggestAsTheyWere) {
  azookey::host::EngineConfig cfg;
  for (const std::string mode : {"rank", "suggest"}) {
    SCOPED_TRACE(mode);
    cfg.typo_correction_mode = mode;
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電機"}});
    LearnDenki(f, 8);
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    std::vector<std::string> surfaces;
    for (const auto& c : result.candidates) surfaces.push_back(c.surface);
    ASSERT_FALSE(surfaces.empty());
    EXPECT_EQ(surfaces.front(), "天気");
    if (mode == "suggest") {
      for (const char* word : {"電気", "電機", "転義"})
        EXPECT_EQ(std::count(surfaces.begin(), surfaces.end(), word), 0) << word;
      continue;
    }
    const std::vector<std::string> expected = {"天気", "電機", "電気", "転義"};
    ASSERT_GE(surfaces.size(), expected.size());
    surfaces.resize(expected.size());
    EXPECT_EQ(surfaces, expected);
    // The reconverted word takes the reading and the (strong pattern's empty) label of 電気.
    EXPECT_EQ(result.candidates[1].reading, "でんき");
    EXPECT_TRUE(result.candidates[1].description.empty());
  }
}

// Section 12.16 (DEV-2406): a lead's reconversion that writes kana only (the reading itself, or
// デンキ) or writes the conversion's first candidate withdraws the lead: the first candidate stays
// first, the lead's dictionary word follows it, and the frame's head is not converted again.
// AnAggressiveLeadsReconversionWithAndWithoutAConversionCandidate covers a failed one.
TEST(EngineTypoCorrectionTest, AnAggressiveLeadsReconversionMayWithdrawTheLead) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  const std::vector<std::vector<std::pair<std::string, std::string>>> converters = {
      // でんき is unknown: the converter answers with the reading itself.
      {{"てんき", "天気"}, {"てんぎ", "天儀"}},
      {{"てんき", "天気"}, {"でんき", "デンキ"}, {"てんぎ", "天儀"}},
      {{"てんき", "天気"}, {"でんき", "天気"}, {"てんぎ", "天儀"}},
  };
  for (const auto& words : converters) {
    SCOPED_TRACE(words[1].second);
    TypoHypothesisEngine f(cfg, words);
    LearnDenki(f, 8);
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    std::vector<std::string> surfaces;
    for (const auto& c : result.candidates) surfaces.push_back(c.surface);
    const std::vector<std::string> expected = {"天気", "電気", "転義"};
    ASSERT_GE(surfaces.size(), expected.size());
    surfaces.resize(expected.size());
    EXPECT_EQ(surfaces, expected);
    EXPECT_EQ(result.candidates[1].reading, "でんき");
    EXPECT_EQ(result.candidates[1].debug_info, "typo-correction");
    // 天儀, the conversion of the frame's head てんぎ, is not shown.
    EXPECT_TRUE(std::none_of(result.candidates.begin(), result.candidates.end(),
                             [](const auto& c) { return c.surface == "天儀"; }));
  }
}

// Section 12.5 strong_pat: a reading that does not activate (its first candidate a dictionary
// word well ahead of the second) still gets the word of a strong pattern, and only that word.
TEST(EngineTypoCorrectionTest, OnlyAStrongPatternCorrectsAReadingThatDoesNotActivate) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  TypoHypothesisEngine f(cfg);
  azookey::learning::UserWord tenki;
  tenki.word = "天気";
  tenki.ruby = "てんき";
  ASSERT_TRUE(f.engine->AddUserWord(tenki));
  ASSERT_TRUE(f.Suggested("てんき").empty());
  LearnDenki(f, 2);
  EXPECT_TRUE(f.Suggested("てんき").empty());
  LearnDenki(f, 1);
  EXPECT_EQ(f.Suggested("てんき"), (std::vector<std::string>{"電気"}));
}

// The v1 pair's reading is not made again as a hypothesis, and a reset of the typo store drops
// the patterns the index held.
TEST(EngineTypoCorrectionTest, TheV1PairsReadingAndAResetPatternMakeNoHypothesis) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_min_count = 1;
  {
    // 転機 is a second candidate of the conversion, after the hypothesis words.
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"てんき", "転機"}});
    ASSERT_TRUE(f.engine->ObserveTypo("てんき", "でんき", kNowBase));
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    size_t denki = 0;
    for (const auto& c : result.candidates)
      if (c.debug_info == "typo-correction" && c.reading == "でんき") ++denki;
    EXPECT_EQ(denki, 1u);
    ASSERT_FALSE(result.candidates.empty());
    EXPECT_EQ(result.candidates.front().reading, "でんき");
    // Decision 5: the v1 suggestion, the first candidate, the hypothesis words, then the rest.
    std::vector<std::string> surfaces;
    for (const auto& c : result.candidates) surfaces.push_back(c.surface);
    EXPECT_EQ(surfaces, (std::vector<std::string>{"でんき", "天気", "転義", "転機"}));
  }
  cfg.typo_min_count = 3;
  TypoHypothesisEngine f(cfg);
  LearnDenki(f, 3);
  const auto denki_label = [&f] {
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    for (const auto& c : result.candidates)
      if (c.surface == "電気") return std::optional<std::string>(c.description);
    return std::optional<std::string>();
  };
  EXPECT_EQ(denki_label(), "");
  ASSERT_EQ(f.engine->ResetLearningStore(azookey::host::LearningDataStore::Typo),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_EQ(denki_label(), "もしかして: でんき");
}

// Decision 5: a hypothesis word read from another reading does not hide the v1 suggestion of the
// same surface (てんきい converts to 電気, the word of the hypothesis でんき); it leaves instead.
TEST(EngineTypoCorrectionTest, AV1SuggestionTakesTheSurfaceOfAHypothesisWord) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_min_count = 1;
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"てんきい", "電気"}});
  ASSERT_TRUE(f.engine->ObserveTypo("てんき", "てんきい", kNowBase));
  const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
  EXPECT_TRUE(result.corrected_reading.empty());
  ASSERT_GE(result.candidates.size(), 3u);
  EXPECT_EQ(result.candidates[0].surface, "電気");
  EXPECT_EQ(result.candidates[0].reading, "てんきい");
  EXPECT_EQ(result.candidates[1].surface, "天気");
  EXPECT_EQ(result.candidates[2].surface, "転義");
  EXPECT_EQ(std::count_if(result.candidates.begin(), result.candidates.end(),
                          [](const azookey::core::Candidate& c) { return c.surface == "電気"; }),
            1);
}

TEST(EngineTypoCorrectionTest, AForgottenPatternLeavesTheIndex) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_min_count = 3;
  TypoHypothesisEngine f(cfg);
  LearnDenki(f, 3);
  const auto denki_label = [&f] {
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    for (const auto& c : result.candidates)
      if (c.surface == "電気") return std::optional<std::string>(c.description);
    return std::optional<std::string>();
  };
  EXPECT_EQ(denki_label(), "");
  const auto listed =
      f.engine->ListLearningEntries(azookey::host::LearningDataStore::Typo, "", 0, 10);
  const auto pattern = std::find_if(
      listed.entries.begin(), listed.entries.end(),
      [](const auto& entry) { return entry.channel == azookey::host::kTypoPatternChannel; });
  ASSERT_NE(pattern, listed.entries.end());
  EXPECT_EQ(f.engine->ForgetLearningEntry(azookey::host::LearningDataStore::Typo, pattern->id),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  EXPECT_EQ(denki_label(), "もしかして: でんき");
}

// The typo store's crypto with a switch that makes its saves fail at the write.
class SwitchableTypoCrypto final : public azookey::learning::ByteCrypto {
 public:
  bool fail_encrypt{false};
  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    return !fail_encrypt && azookey::learning::test::Crypto().Encrypt(plain, cipher);
  }
  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    return azookey::learning::test::Crypto().Decrypt(cipher, plain);
  }
};

// Section 12.8 (DEV-2430): a save applies the retention limits in memory before it writes, so
// one whose write fails has dropped events all the same, and the reading pair history (section
// 12.11) must not count them. The observation that was not written is saved by the next flush.
TEST(EngineTypoCorrectionTest, AFailedSaveLeavesNoTrimmedReadingPairInTheHistory) {
  using azookey::learning::TypoPatternOutcome;
  SwitchableTypoCrypto crypto;
  azookey::learning::TypoLearningLimits limits;
  limits.max_age_sec = 100;
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  // Long enough that the flush worker does not save during the test.
  cfg.learning_flush_interval_sec = 3600;
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}}, crypto, limits);
  const auto first_surface = [&f] {
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    return result.candidates.empty() ? std::string() : result.candidates.front().surface;
  };
  const auto store_holds_pair = [&f] {
    const auto pairs = f.typo.EventReadingPairs();
    return std::any_of(pairs.begin(), pairs.end(),
                       [](const auto& pair) { return pair.observed_reading == "てんき"; });
  };
  // The pair's only accept is past the age limit; the other pair's keep the pattern confident.
  RecordDenkiPattern(f, 1, "てんき", "でんき", TypoPatternOutcome::Accept, kNowBase - 200);
  RecordDenkiPattern(f, 16, "とうき", "どうき", TypoPatternOutcome::Accept);
  ASSERT_TRUE(store_holds_pair());
  ASSERT_EQ(first_surface(), "電気");

  crypto.fail_encrypt = true;
  // The start of a burst saves at once.
  ASSERT_TRUE(f.engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  ASSERT_FALSE(store_holds_pair());
  EXPECT_EQ(first_surface(), "天気");

  crypto.fail_encrypt = false;
  EXPECT_TRUE(f.engine->FlushLearningStore());
  EXPECT_EQ(SavedTypoPairs(f.temp.File("typo.tsv")), 1u);
}

// The same for the pattern index: a pattern over the count limit is gone from the store after a
// failed save, so its word is a plain suggestion again.
TEST(EngineTypoCorrectionTest, AFailedSaveLeavesNoTrimmedPatternInTheIndex) {
  using azookey::learning::TypoPatternOutcome;
  SwitchableTypoCrypto crypto;
  azookey::learning::TypoLearningLimits limits;
  limits.max_patterns = 1;
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_min_count = 3;
  cfg.learning_flush_interval_sec = 3600;
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}}, crypto, limits);
  const auto denki_label = [&f] {
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    for (const auto& c : result.candidates)
      if (c.surface == "電気") return std::optional<std::string>(c.description);
    return std::optional<std::string>();
  };
  azookey::learning::TypoPatternEvent newer;
  newer.observed_pattern = "i_sub_u";
  newer.intended_pattern = "u_sub_i";
  newer.typo_type = "adjacent_key";
  newer.observed_reading = "たべり";
  newer.corrected_reading = "たべる";
  newer.now_epoch_sec = kNowBase;
  ASSERT_TRUE(f.typo.RecordPatternEvent(newer).has_value());
  // Sets the store again, which drops the index.
  RecordDenkiPattern(f, 3, "てんき", "でんき", TypoPatternOutcome::Accept, kNowBase - 1);
  ASSERT_EQ(f.typo.Patterns().size(), 2u);
  ASSERT_EQ(denki_label(), "");

  crypto.fail_encrypt = true;
  ASSERT_TRUE(f.engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  ASSERT_EQ(f.typo.Patterns().size(), 1u);
  EXPECT_EQ(denki_label(), "もしかして: でんき");
}

// DEV-2429: whatever happens to a store, what TypoLearningCache hands out is what an index and a
// history built from the whole store hold, a record or a save carries the entries it did not
// touch over, and a version handed out before stays as it was.
TEST(TypoLearningCacheTest, TheVersionsFollowTheStoreThroughAnySequence) {
  using azookey::host::TypoPatternAppHistory;
  using azookey::host::TypoPatternIndex;
  using azookey::host::TypoReadingPairHistory;
  using azookey::learning::TypoPatternOutcome;
  const std::string types[] = {"adjacent_key", "extra_char"};
  const std::string app_names[] = {"", "a.exe", "b.exe"};
  const std::string observed_readings[] = {"てんき", "とうき", "たべり"};
  const std::string corrected_readings[] = {"でんき", "どうき", "たべる", "てんぎ"};
  const auto patterns_of = [](size_t i) {
    const std::string letter(1, static_cast<char>('a' + i));
    return azookey::host::TypoPatternPair{letter + "_sub_z", "z_sub_" + letter};
  };
  constexpr size_t kPatterns = 7;
  int64_t highest_id = 0;

  const auto fields = [](const azookey::learning::TypoPatternRecord* row) {
    using Fields = std::tuple<int64_t, uint32_t, uint32_t, std::optional<uint64_t>, double,
                              uint64_t, uint64_t>;
    return row ? std::optional<Fields>(std::in_place, row->id, row->accept_count, row->reject_count,
                                       row->last_used_at, row->confidence, row->created_at,
                                       row->updated_at)
               : std::nullopt;
  };
  const auto expect_same_patterns = [&](const TypoPatternIndex& actual,
                                        const TypoPatternIndex& expected) {
    EXPECT_EQ(actual.max_accept_count(), expected.max_accept_count());
    for (const auto& type : types)
      for (size_t i = 0; i < kPatterns; ++i)
        EXPECT_TRUE(fields(actual.Find(type, patterns_of(i))) ==
                    fields(expected.Find(type, patterns_of(i))))
            << type << ' ' << i;
    for (int64_t id = 1; id <= highest_id; ++id)
      EXPECT_TRUE(fields(actual.FindById(std::to_string(id))) ==
                  fields(expected.FindById(std::to_string(id))))
          << "id " << id;
  };
  const auto expect_same_pairs = [&](const TypoReadingPairHistory& actual,
                                     const TypoReadingPairHistory& expected) {
    for (const auto& observed : observed_readings)
      for (const auto& corrected : corrected_readings) {
        SCOPED_TRACE(observed + " " + corrected);
        const auto* const a = actual.Find(observed, corrected);
        const auto* const e = expected.Find(observed, corrected);
        ASSERT_EQ(a != nullptr, e != nullptr);
        if (!a) continue;
        EXPECT_EQ(a->accept_count, e->accept_count);
        EXPECT_EQ(a->reject_count, e->reject_count);
        EXPECT_EQ(actual.Accepted(observed, corrected), expected.Accepted(observed, corrected));
      }
  };
  // Rows in pairs as well, whose counts add up.
  const auto expect_same_apps = [&](const TypoPatternAppHistory& actual,
                                    const TypoPatternAppHistory& expected) {
    for (int64_t id = 1; id <= highest_id; ++id) {
      EXPECT_EQ(actual.DominantApp({id}), expected.DominantApp({id})) << "id " << id;
      EXPECT_EQ(actual.DominantApp({id, id + 1}), expected.DominantApp({id, id + 1}))
          << "id " << id;
    }
  };
  // The keys of `next` whose record is not the very one of `previous`.
  const auto replaced = [&](const TypoPatternIndex& previous, const TypoPatternIndex& next) {
    size_t count = 0;
    for (const auto& type : types)
      for (size_t i = 0; i < kPatterns; ++i) {
        const auto* const record = next.Find(type, patterns_of(i));
        if (record && record != previous.Find(type, patterns_of(i))) ++count;
      }
    return count;
  };

  // The reading pairs of `next` that are the very ones of `previous`. A change copies the other
  // pairs of its part as well, so the test asks for some of them over all steps.
  const auto carried_over = [&](const TypoReadingPairHistory& previous,
                                const TypoReadingPairHistory& next) {
    size_t count = 0;
    for (const auto& observed : observed_readings)
      for (const auto& corrected : corrected_readings) {
        const auto* const pair = next.Find(observed, corrected);
        if (pair && pair == previous.Find(observed, corrected)) ++count;
      }
    return count;
  };

  SwitchableTypoCrypto crypto;
  // Every limit takes rows out during the test.
  azookey::learning::TypoLearningLimits limits;
  limits.max_age_sec = 60;
  limits.max_rows = 25;
  limits.max_patterns = 9;
  // The v2 store has a fixed name, so each store has its own directory.
  ScopedTempDirectory directories[2];
  azookey::learning::TypoLearningStore stores[] = {
      azookey::learning::TypoLearningStore(directories[0].File("typo.tsv"), &crypto, limits),
      azookey::learning::TypoLearningStore(directories[1].File("typo.tsv"), &crypto, limits)};
  for (auto& store : stores)
    ASSERT_EQ(store.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);

  struct Held {
    std::shared_ptr<const TypoPatternIndex> patterns;
    std::shared_ptr<const TypoReadingPairHistory> pairs;
    std::shared_ptr<const TypoPatternAppHistory> apps;
    TypoPatternIndex patterns_then;
    TypoReadingPairHistory pairs_then;
    TypoPatternAppHistory apps_then;
  };
  std::vector<Held> held;
  azookey::host::TypoLearningCache cache;
  std::mt19937 random(2429);
  size_t active = 0;
  size_t trimmed_patterns = 0;
  size_t trimmed_events = 0;
  size_t trimmed_by_failed_saves = 0;
  size_t pairs_carried_by_records = 0;
  size_t pairs_carried_by_trims = 0;
  uint64_t now = kNowBase;
  for (int step = 0; step < 150 && !testing::Test::HasFailure(); ++step) {
    now += random() % 4;
    const auto op = random() % 100;
    SCOPED_TRACE(testing::Message() << "step " << step << " op " << op);
    auto& store = stores[active];
    const auto previous = cache.Patterns(store);
    const auto previous_pairs = cache.ReadingPairs(store);
    const auto previous_apps = cache.Apps(store);
    const auto rows_before = store.Patterns().size();
    const auto events_before = store.EventCount();
    azookey::learning::TypoPatternEvent event;
    const auto patterns = patterns_of(random() % kPatterns);
    event.observed_pattern = patterns.observed;
    event.intended_pattern = patterns.intended;
    event.typo_type = types[random() % 2];
    if (random() % 2 == 0) event.keyboard_layout = "auto";
    event.observed_reading = observed_readings[random() % 3];
    event.corrected_reading = corrected_readings[random() % 4];
    event.outcome = random() % 3 == 0 ? TypoPatternOutcome::Reject : TypoPatternOutcome::Accept;
    event.now_epoch_sec = now - random() % 20;
    event.app_name = app_names[random() % 3];
    if (op < 70) {
      const auto id = cache.Record(store, event);
      ASSERT_TRUE(id.has_value());
      EXPECT_LE(replaced(*previous, *cache.Patterns(store)), 1u);
      pairs_carried_by_records += carried_over(*previous_pairs, *cache.ReadingPairs(store));
      EXPECT_EQ(cache.Apps(store) == previous_apps,
                event.app_name.empty() || event.outcome == TypoPatternOutcome::Reject);
    } else if (op < 74) {
      event.observed_pattern = "a raw key";
      EXPECT_FALSE(cache.Record(store, event).has_value());
      EXPECT_EQ(cache.Patterns(store), previous);
      EXPECT_EQ(cache.ReadingPairs(store), previous_pairs);
      EXPECT_EQ(cache.Apps(store), previous_apps);
    } else if (op < 90) {
      crypto.fail_encrypt = random() % 3 == 0;
      EXPECT_EQ(cache.Save(store, now), !crypto.fail_encrypt);
      const auto rows_gone = rows_before - store.Patterns().size();
      const auto events_gone = events_before - store.EventCount();
      EXPECT_LE(replaced(*previous, *cache.Patterns(store)), rows_gone);
      if (rows_gone == 0) EXPECT_EQ(cache.Patterns(store), previous);
      if (events_gone == 0) EXPECT_EQ(cache.Apps(store), previous_apps);
      if (events_gone == 0)
        EXPECT_EQ(cache.ReadingPairs(store), previous_pairs);
      else
        pairs_carried_by_trims += carried_over(*previous_pairs, *cache.ReadingPairs(store));
      trimmed_patterns += rows_gone;
      trimmed_events += events_gone;
      if (crypto.fail_encrypt) trimmed_by_failed_saves += rows_gone + events_gone;
      crypto.fail_encrypt = false;
    } else if (op < 93) {
      EXPECT_NE(store.ForgetPattern(event.observed_pattern, event.intended_pattern, now),
                azookey::learning::TypoForgetResult::Failed);
      cache.Drop();
    } else if (op < 95) {
      EXPECT_TRUE(store
                      .MergePatterns(stores[1 - active].Patterns(),
                                     azookey::learning::ImportConflictPolicy::Merge, now)
                      .has_value());
      cache.Drop();
    } else if (op < 96) {
      EXPECT_TRUE(store.ResetAll(now));
      cache.Drop();
    } else {
      // The cache notices another store by itself.
      active = 1 - active;
    }

    const auto rows = stores[active].Patterns();
    for (const auto& row : rows) highest_id = (std::max)(highest_id, row.id);
    const TypoPatternIndex whole(rows);
    const TypoReadingPairHistory whole_pairs(stores[active].EventReadingPairs());
    expect_same_patterns(*cache.Patterns(stores[active]), whole);
    expect_same_pairs(*cache.ReadingPairs(stores[active]), whole_pairs);
    const TypoPatternAppHistory whole_apps(stores[active].PatternAppAccepts());
    expect_same_apps(*cache.Apps(stores[active]), whole_apps);
    for (const auto& row : rows)
      EXPECT_EQ(whole_apps.DominantApp({row.id}), stores[active].DominantApp(row.id));
    if (step % 25 == 0)
      held.push_back({cache.Patterns(stores[active]), cache.ReadingPairs(stores[active]),
                      cache.Apps(stores[active]), whole, whole_pairs, whole_apps});
  }
  EXPECT_GT(trimmed_patterns, 0u);
  EXPECT_GT(trimmed_events, 0u);
  EXPECT_GT(trimmed_by_failed_saves, 0u);
  EXPECT_GT(pairs_carried_by_records, 0u);
  EXPECT_GT(pairs_carried_by_trims, 0u);
  for (const auto& version : held) {
    expect_same_patterns(*version.patterns, version.patterns_then);
    expect_same_pairs(*version.pairs, version.pairs_then);
    expect_same_apps(*version.apps, version.apps_then);
  }
}

// Sections 12.9 and 12.12: of two words learned alike, the one whose pattern was accepted in the
// request's app comes first in the frame. Without typoCorrection.recordAppName, a usable app name
// or a normal request the result is the one without an app, whatever the store holds.
TEST(EngineTypoCorrectionTest, TheAppOfTheRequestOrdersTheFrameOnlyWhileAppNamesAreRecorded) {
  using Row = std::tuple<std::string, std::string, std::string, double>;
  const auto learn = [](TypoHypothesisEngine& f, uint32_t accepts) {
    for (const auto& [reading, surface, app] :
         {std::tuple{"でんき", "電気", "denki.exe"}, std::tuple{"てんぎ", "転義", "tengi.exe"}}) {
      const std::string target = reading;
      const auto hypotheses = azookey::correction::GenerateReadingHypotheses({"てんき", ""});
      const auto hypothesis =
          std::find_if(hypotheses.begin(), hypotheses.end(),
                       [&](const auto& h) { return h.reading == target && h.typo_type; });
      ASSERT_NE(hypothesis, hypotheses.end());
      const auto patterns = azookey::host::AbstractCorrectionEdits(hypothesis->edits);
      ASSERT_TRUE(patterns.has_value());
      azookey::learning::TypoPatternEvent event;
      event.observed_pattern = patterns->observed;
      event.intended_pattern = patterns->intended;
      event.typo_type = std::string(azookey::correction::TypoTypeName(*hypothesis->typo_type));
      event.observed_reading = "てんき";
      event.corrected_reading = reading;
      event.selected_surface = surface;
      event.app_name = app;
      event.now_epoch_sec = kNowBase;
      for (uint32_t i = 0; i < accepts; ++i)
        ASSERT_TRUE(f.typo.RecordPatternEvent(event).has_value());
    }
    f.engine->SetTypoStore(&f.typo);
  };
  const auto query = [](TypoHypothesisEngine& f, const std::string& app, bool secure = false) {
    azookey::host::MixedConversionOptions mixed;
    mixed.app_name = app;
    mixed.secure = secure;
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr, 0, false,
                                                    nullptr, nullptr, &mixed);
    std::vector<Row> rows;
    for (const auto& c : result.candidates)
      rows.emplace_back(c.surface, c.reading, c.description, c.score);
    return rows;
  };
  const auto frame = [](const std::vector<Row>& rows) {
    std::vector<std::string> out;
    for (const auto& row : rows)
      if (std::get<0>(row) == "電気" || std::get<0>(row) == "転義") out.push_back(std::get<0>(row));
    return out;
  };
  azookey::host::EngineConfig cfg;
  cfg.typo_record_app_name = true;
  cfg.learning_flush_interval_sec = 3600;
  for (const std::string mode : {"rank", "aggressive"}) {
    SCOPED_TRACE(mode);
    cfg.typo_correction_mode = mode;
    TypoHypothesisEngine f(cfg);
    ASSERT_NO_FATAL_FAILURE(learn(f, 3));
    const auto plain = query(f, "");
    ASSERT_EQ(frame(plain).size(), 2u);
    EXPECT_EQ(frame(query(f, "denki.exe")), (std::vector<std::string>{"電気", "転義"}));
    EXPECT_EQ(frame(query(f, "C:\\Apps\\Tengi.EXE")), (std::vector<std::string>{"転義", "電気"}));
    for (const auto& app :
         {std::string("other.exe"), std::string(257, 'a') + ".exe", std::string("tengi\x01.exe")})
      EXPECT_EQ(query(f, app), plain);
    for (const auto* app : {"denki.exe", "tengi.exe"}) EXPECT_EQ(query(f, app, true), plain);

    // Off, the names already in the store no longer count; on again, they do.
    auto changed = f.engine->config();
    changed.typo_record_app_name = false;
    f.engine->ApplyConfig(changed);
    for (const auto* app : {"denki.exe", "tengi.exe"}) EXPECT_EQ(query(f, app), plain);
    changed.typo_record_app_name = true;
    f.engine->ApplyConfig(changed);
    EXPECT_EQ(frame(query(f, "denki.exe")), (std::vector<std::string>{"電気", "転義"}));
    EXPECT_EQ(frame(query(f, "tengi.exe")), (std::vector<std::string>{"転義", "電気"}));
  }

  // Both may lead under aggressive: the word that does is the same in every app. Their readings
  // convert to them, so the lead's reconversion (section 12.16) keeps it.
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}, {"てんぎ", "転義"}});
  ASSERT_NO_FATAL_FAILURE(learn(f, 8));
  const auto lead = query(f, "").front();
  ASSERT_NE(std::get<0>(lead), "天気");
  for (const auto* app : {"denki.exe", "tengi.exe"}) EXPECT_EQ(query(f, app).front(), lead);
}

// DEV-2429: an import changes the store past the index a query holds, so the next query reads the
// store again and the imported pattern's word is no longer a plain suggestion.
TEST(EngineTypoCorrectionTest, AnImportedPatternReachesTheNextQuery) {
  using azookey::host::LearningDataStore;
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  cfg.learning_flush_interval_sec = 3600;
  TypoHypothesisEngine f(cfg);
  f.engine->SetBackupCrypto(&azookey::learning::test::Crypto());
  // The import applies the retention limits at the wall clock.
  const auto now = WallClockEpochSecForTest();
  const auto denki_label = [&]() -> std::optional<std::string> {
    const auto result = f.engine->QueryCandidatesEx("てんき", "", now, nullptr);
    for (const auto& c : result.candidates)
      if (c.surface == "電気") return c.description;
    return std::nullopt;
  };
  RecordDenkiPattern(f, 3, "てんき", "でんき", azookey::learning::TypoPatternOutcome::Accept, now);
  ASSERT_EQ(denki_label(), "");
  const auto archive = f.temp.File("typo.zip");
  ASSERT_EQ(f.engine->ExportLearningData({LearningDataStore::Typo}, archive, true, {}).error,
            azookey::host::BackupError::None);
  ASSERT_EQ(f.engine->ResetLearningStore(LearningDataStore::Typo),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  ASSERT_EQ(denki_label(), "もしかして: でんき");
  ASSERT_EQ(f.engine
                ->ImportLearningData({LearningDataStore::Typo}, archive,
                                     azookey::learning::ImportConflictPolicy::Merge)
                .error,
            azookey::host::BackupError::None);
  EXPECT_EQ(denki_label(), "");
}

// Section 12.16 (DEV-2150 plan X): the first candidate of the conversion of the frame's first
// reading goes before that word, with its reading and label, and the frame keeps to
// maxReadingHypotheses words.
TEST(EngineTypoCorrectionTest, TheFramesFirstReadingIsConvertedAgain) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  for (const uint32_t max_words : {3u, 2u}) {
    SCOPED_TRACE(max_words);
    cfg.typo_max_reading_hypotheses = max_words;
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電機製品"}, {"てんぎ", "天儀式"}});
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    ASSERT_GE(result.candidates.size(), 3u);
    EXPECT_EQ(result.candidates[0].surface, "天気");
    const auto& added = result.candidates[1];
    const auto& head = result.candidates[2];
    EXPECT_EQ(added.surface, head.reading == "でんき" ? "電機製品" : "天儀式");
    EXPECT_EQ(added.reading, head.reading);
    EXPECT_EQ(added.debug_info, "typo-correction");
    EXPECT_EQ(added.description, "もしかして: " + head.reading);
    EXPECT_EQ(head.surface, head.reading == "でんき" ? "電気" : "転義");
    EXPECT_TRUE(head.rerank_signals.is_typo_corrected);
    ASSERT_TRUE(head.rerank_signals.typo_confidence.has_value());
    EXPECT_TRUE(added.rerank_signals.is_typo_corrected);
    EXPECT_EQ(added.rerank_signals.typo_confidence, head.rerank_signals.typo_confidence);
    EXPECT_EQ(added.rerank_signals.candidate_length, head.reading == "でんき" ? 4U : 3U);
    EXPECT_EQ(f.Suggested("てんき").size(), size_t{max_words});
  }
}

// A conversion whose first candidate is written in kana alone or is shown already (here the word
// itself) adds nothing.
TEST(EngineTypoCorrectionTest, AShownOrKanaReconversionAddsNothing) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  for (const auto& words : std::vector<std::vector<std::pair<std::string, std::string>>>{
           {{"てんき", "天気"}, {"でんき", "デンキ"}, {"てんぎ", "てんぎー"}},
           {{"てんき", "天気"}, {"でんき", "電気"}, {"てんぎ", "転義"}}}) {
    SCOPED_TRACE(words.size());
    TypoHypothesisEngine f(cfg, words);
    auto suggested = f.Suggested("てんき");
    std::sort(suggested.begin(), suggested.end());
    EXPECT_EQ(suggested, (std::vector<std::string>{"転義", "電気"}));
  }
}

// Section 12.16 (DEV-2406): under aggressive the request's one reconversion goes to the lead's
// reading. Its first candidate leads with the lead's reading, unlabelled; the lead's dictionary
// word follows the conversion's first candidate; the frame's head is not converted again; and
// the lead counts toward maxReadingHypotheses, so the word pushed past the cap leaves.
TEST(EngineTypoCorrectionTest, AnAggressiveLeadIsReconvertedAndCountsTowardTheCap) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  for (const uint32_t max_words : {3u, 2u}) {
    SCOPED_TRACE(max_words);
    cfg.typo_max_reading_hypotheses = max_words;
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電機"}, {"てんぎ", "天儀"}});
    LearnDenki(f, 8);
    azookey::host::MixedConversionOptions options;
    options.capture_typo_words = true;
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr, 0, false,
                                                    nullptr, nullptr, &options);
    std::vector<std::string> surfaces;
    for (const auto& c : result.candidates) surfaces.push_back(c.surface);
    const std::vector<std::string> expected =
        max_words == 3 ? std::vector<std::string>{"電機", "天気", "電気", "転義"}
                       : std::vector<std::string>{"電機", "天気", "電気"};
    ASSERT_GE(surfaces.size(), expected.size());
    surfaces.resize(expected.size());
    EXPECT_EQ(surfaces, expected);
    EXPECT_TRUE(std::none_of(result.candidates.begin(), result.candidates.end(),
                             [](const auto& c) { return c.surface == "天儀"; }));
    const auto& lead = result.candidates[0];
    EXPECT_EQ(lead.reading, "でんき");
    EXPECT_EQ(lead.debug_info, "typo-correction");
    EXPECT_TRUE(lead.description.empty());
    EXPECT_DOUBLE_EQ(lead.score, result.candidates[1].score);
    EXPECT_EQ(result.candidates[2].reading, "でんき");
    EXPECT_EQ(result.candidates[2].debug_info, "typo-correction");
    // The commit match reads the reconverted word as the shown first correction.
    std::vector<std::pair<std::string, bool>> words;
    for (const auto& word : result.typo_words)
      if (word.reading == "でんき") words.emplace_back(word.surface, word.first);
    std::sort(words.begin(), words.end());
    EXPECT_EQ(words, (std::vector<std::pair<std::string, bool>>{{"電機", true}, {"電気", false}}));
  }
}

// neural-reranker-nll-spec section B13 (DEV-2308) on てんき's two hypothesis words. The surfaces
// the frame holds when it takes one word, and the observation of the request.
struct HypothesisNllRun {
  std::vector<std::string> suggested;
  std::optional<azookey::host::TypoHypothesisNllObservation> observed;
};
HypothesisNllRun RunHypothesisNll(const azookey::host::EngineConfig& cfg, bool opt_in,
                                  azookey::host::InferenceEngine::TypoHypothesisNllForTests hook,
                                  bool secure = false) {
  TypoHypothesisEngine f(cfg);
  HypothesisNllRun run;
  f.engine->SetTypoHypothesisNllObserverForBench(
      [&run](const azookey::host::TypoHypothesisNllObservation& observed) {
        run.observed = observed;
      });
  if (hook) f.engine->SetTypoHypothesisNllForTests(std::move(hook));
  azookey::host::MixedConversionOptions options;
  options.typo_hypothesis_nll = opt_in;
  options.nll_privacy_secure = secure;
  run.suggested = f.Suggested("てんき", &options);
  return run;
}

azookey::host::EngineConfig HypothesisNllConfig() {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  cfg.typo_max_reading_hypotheses = 1;
  cfg.typo_hypothesis_nll.enabled = true;
  return cfg;
}

// Section B13: NLL puts the word it prefers in the one place of the frame, under the typed
// reading's prompt (one call) or each hypothesis's own (one call per word). Disabled, or on a
// request that did not opt in (a QueryBatchConversion chunk), the typo_score order stays and
// nothing is scored.
TEST(EngineTypoCorrectionTest, TheHypothesisNllOrderPicksTheFramesWord) {
  auto cfg = HypothesisNllConfig();
  cfg.typo_hypothesis_nll.enabled = false;
  const auto off = RunHypothesisNll(cfg, true, nullptr);
  ASSERT_TRUE(off.observed.has_value());
  EXPECT_EQ(off.observed->reason, "disabled");
  ASSERT_EQ(off.observed->words.size(), 2u);
  for (const auto& word : off.observed->words) {
    EXPECT_TRUE(word.eligible);
    EXPECT_TRUE(word.target);
    EXPECT_FALSE(word.shown);
    EXPECT_FALSE(word.lead);
  }
  ASSERT_EQ(off.suggested.size(), 1u);
  const std::string first = off.suggested.front();
  const std::string second = first == "電気" ? "転義" : "電気";
  const std::string second_reading = second == "電気" ? "でんき" : "てんぎ";

  // The second word of the typo_score order scores lower.
  std::vector<std::pair<std::string, std::vector<std::string>>> calls;
  const auto prefer_second = [&](const std::string& reading, std::span<const std::string> surfaces,
                                 const azookey::core::ConversionContext& context) {
    EXPECT_TRUE(context.deadline.has_value());
    EXPECT_FALSE(context.live);
    calls.emplace_back(reading, std::vector<std::string>(surfaces.begin(), surfaces.end()));
    azookey::host::NllEvaluation evaluation;
    for (const auto& surface : surfaces) evaluation.scores.push_back(surface == second ? 1.0 : 5.0);
    return evaluation;
  };
  const auto typed = RunHypothesisNll(HypothesisNllConfig(), true, prefer_second);
  EXPECT_EQ(typed.suggested, (std::vector<std::string>{second}));
  ASSERT_TRUE(typed.observed.has_value());
  EXPECT_EQ(typed.observed->reason, "applied");
  EXPECT_EQ(typed.observed->reordered, (std::vector<size_t>{1, 0}));
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls[0].first, "てんき");
  EXPECT_EQ(calls[0].second, (std::vector<std::string>{first, second}));

  calls.clear();
  cfg = HypothesisNllConfig();
  cfg.typo_hypothesis_nll.prompt = azookey::host::TypoHypothesisNllPrompt::HypothesisReading;
  const auto own = RunHypothesisNll(cfg, true, prefer_second);
  EXPECT_EQ(own.suggested, (std::vector<std::string>{second}));
  ASSERT_EQ(calls.size(), 2u);
  EXPECT_EQ(calls[1].first, second_reading);
  EXPECT_EQ(calls[1].second, (std::vector<std::string>{second}));

  // top_n 1 leaves a single target: nothing to reorder, nothing scored.
  calls.clear();
  cfg = HypothesisNllConfig();
  cfg.typo_hypothesis_nll.top_n = 1;
  const auto single = RunHypothesisNll(cfg, true, prefer_second);
  EXPECT_EQ(single.suggested, off.suggested);
  ASSERT_TRUE(single.observed.has_value());
  EXPECT_EQ(single.observed->reason, "no_target");
  EXPECT_TRUE(calls.empty());

  // Not opted in: as disabled.
  const auto chunk = RunHypothesisNll(HypothesisNllConfig(), false, prefer_second);
  EXPECT_EQ(chunk.suggested, off.suggested);
  ASSERT_TRUE(chunk.observed.has_value());
  EXPECT_EQ(chunk.observed->reason, "disabled");
  EXPECT_TRUE(calls.empty());

  // The Fast lane (copilot-pc-backend-spec section 6.2) runs no NLL pass: as disabled.
  cfg = HypothesisNllConfig();
  cfg.inference_lane = azookey::host::InferenceLane::Fast;
  const auto fast = RunHypothesisNll(cfg, true, prefer_second);
  EXPECT_EQ(fast.suggested, off.suggested);
  ASSERT_TRUE(fast.observed.has_value());
  EXPECT_EQ(fast.observed->reason, "disabled");
  EXPECT_TRUE(calls.empty());
}

// Section B13: a budget overrun, a failure, or no finite score leaves the typo_score order (all
// or nothing); a secure request (section B10, DEV-2227) is not scored, nor one the model did not
// convert.
TEST(EngineTypoCorrectionTest, TheHypothesisNllFallsBackToTheTypoScoreOrder) {
  auto disabled = HypothesisNllConfig();
  disabled.typo_hypothesis_nll.enabled = false;
  const auto off = RunHypothesisNll(disabled, true, nullptr);
  ASSERT_EQ(off.suggested.size(), 1u);
  const std::string second = off.suggested.front() == "電気" ? "転義" : "電気";
  const auto scored = [&](double preferred, double other) {
    return [=](const std::string&, std::span<const std::string> surfaces,
               const azookey::core::ConversionContext&) {
      azookey::host::NllEvaluation evaluation;
      for (const auto& surface : surfaces)
        evaluation.scores.push_back(surface == second ? preferred : other);
      return evaluation;
    };
  };

  // Runs past the budget (5 ms) before it answers with a preference.
  auto cfg = HypothesisNllConfig();
  cfg.typo_hypothesis_nll.budget_ms = 5;
  const auto late =
      RunHypothesisNll(cfg, true,
                       [&](const std::string& reading, std::span<const std::string> surfaces,
                           const azookey::core::ConversionContext& context) {
                         while (std::chrono::steady_clock::now() < *context.deadline)
                           std::this_thread::yield();
                         return scored(1.0, 5.0)(reading, surfaces, context);
                       });
  EXPECT_EQ(late.suggested, off.suggested);
  ASSERT_TRUE(late.observed.has_value());
  EXPECT_EQ(late.observed->reason, "budget_exceeded");
  EXPECT_TRUE(late.observed->reordered.empty());

  const auto failed =
      RunHypothesisNll(HypothesisNllConfig(), true,
                       [](const std::string&, std::span<const std::string>,
                          const azookey::core::ConversionContext&) -> azookey::host::NllEvaluation {
                         throw std::runtime_error("decode failed");
                       });
  EXPECT_EQ(failed.suggested, off.suggested);
  ASSERT_TRUE(failed.observed.has_value());
  EXPECT_EQ(failed.observed->reason, "infer_error");

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const auto invalid = RunHypothesisNll(HypothesisNllConfig(), true, scored(nan, nan));
  EXPECT_EQ(invalid.suggested, off.suggested);
  ASSERT_TRUE(invalid.observed.has_value());
  EXPECT_EQ(invalid.observed->reason, "invalid_score");

  bool called = false;
  const auto secure = RunHypothesisNll(
      HypothesisNllConfig(), true,
      [&](const std::string& reading, std::span<const std::string> surfaces,
          const azookey::core::ConversionContext& context) {
        called = true;
        return scored(1.0, 5.0)(reading, surfaces, context);
      },
      true);
  EXPECT_FALSE(called);
  EXPECT_EQ(secure.suggested, off.suggested);
  ASSERT_TRUE(secure.observed.has_value());
  EXPECT_EQ(secure.observed->reason, "secure_mode");

  // The fixture's converter is not Zenzai.
  const auto unloaded = RunHypothesisNll(HypothesisNllConfig(), true, nullptr);
  EXPECT_EQ(unloaded.suggested, off.suggested);
  ASSERT_TRUE(unloaded.observed.has_value());
  EXPECT_EQ(unloaded.observed->reason, "model_not_loaded");
}

// Section B13: under aggressive the lead is chosen before the reordering, so a reordering that
// applies leaves the first candidate and the typo word marked first as they are without it.
TEST(EngineTypoCorrectionTest, TheHypothesisNllOrderKeepsTheAggressiveLead) {
  // てんき's third hypothesis reading gets a word, so that two wait behind 電気's lead, for one
  // place: the reordering changes which of them the frame holds.
  std::vector<std::string> extra_readings;
  for (const auto& hypothesis : azookey::correction::GenerateReadingHypotheses({"てんき", ""}))
    if (hypothesis.source == azookey::correction::HypothesisSource::TypoCorrection &&
        hypothesis.reading != "でんき" && hypothesis.reading != "てんぎ" &&
        std::find(extra_readings.begin(), extra_readings.end(), hypothesis.reading) ==
            extra_readings.end())
      extra_readings.push_back(hypothesis.reading);
  ASSERT_GE(extra_readings.size(), 1u);
  extra_readings.resize(1);

  struct Outcome {
    std::string front;
    std::vector<std::string> marked_first;
    std::vector<std::string> labelled;  // the section 12.7 suggestions, in order
    std::optional<azookey::host::TypoHypothesisNllObservation> observed;
  };
  const auto run = [&](bool enabled) {
    auto cfg = HypothesisNllConfig();
    cfg.typo_correction_mode = "aggressive";
    cfg.typo_max_reading_hypotheses = 2;
    cfg.typo_hypothesis_nll.enabled = enabled;
    // でんき converts to 電気, so the lead's reconversion (section 12.16) keeps it.
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}});
    azookey::learning::UserWord extra_word;
    extra_word.word = "甲語";
    extra_word.ruby = extra_readings.front();
    EXPECT_TRUE(f.engine->AddUserWord(extra_word));
    LearnDenki(f, 8);
    Outcome outcome;
    f.engine->SetTypoHypothesisNllObserverForBench(
        [&outcome](const azookey::host::TypoHypothesisNllObservation& observed) {
          outcome.observed = observed;
        });
    // The lowest NLL for the last target: the reordering turns the typo_score order around.
    f.engine->SetTypoHypothesisNllForTests([](const std::string&,
                                              std::span<const std::string> surfaces,
                                              const azookey::core::ConversionContext&) {
      azookey::host::NllEvaluation evaluation;
      for (size_t i = 0; i < surfaces.size(); ++i)
        evaluation.scores.push_back(static_cast<double>(surfaces.size() - i));
      return evaluation;
    });
    azookey::host::MixedConversionOptions options;
    options.typo_hypothesis_nll = true;
    options.capture_typo_words = true;
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr, 0, false,
                                                    nullptr, nullptr, &options);
    if (!result.candidates.empty()) outcome.front = result.candidates.front().surface;
    for (const auto& c : result.candidates)
      if (c.debug_info == "typo-correction") outcome.labelled.push_back(c.surface);
    for (const auto& word : result.typo_words)
      if (word.first) outcome.marked_first.push_back(word.surface);
    return outcome;
  };

  const auto off = run(false);
  const auto on = run(true);
  EXPECT_EQ(off.front, "電気");
  EXPECT_EQ(off.marked_first, (std::vector<std::string>{"電気"}));
  ASSERT_TRUE(on.observed.has_value());
  ASSERT_EQ(on.observed->reason, "applied");
  ASSERT_EQ(on.observed->reordered.size(), 2u);
  auto typo_score_order = on.observed->reordered;
  std::sort(typo_score_order.begin(), typo_score_order.end());
  EXPECT_NE(on.observed->reordered, typo_score_order);  // the reordering moved the words
  EXPECT_EQ(on.front, off.front);
  EXPECT_EQ(on.marked_first, off.marked_first);
  EXPECT_NE(on.labelled, off.labelled);  // the frame holds the other word
}

// Sections 12.5 and 12.10 (DEV-2150): dict_best and s1_strength follow the score of the typed
// reading's word. A weak user word lets the hypotheses in, and one below S_STRONG lets a
// confident pattern lead under aggressive.
TEST(EngineTypoCorrectionTest, TheTypedWordsScoreGradesActivationAndTheLead) {
  azookey::host::EngineConfig cfg;
  const auto add_tenki = [](TypoHypothesisEngine& f, std::optional<double> value) {
    azookey::learning::UserWord tenki;
    tenki.word = "天気";
    tenki.ruby = "てんき";
    tenki.value = value;
    ASSERT_TRUE(f.engine->AddUserWord(tenki));
  };
  cfg.typo_correction_mode = "rank";
  {
    TypoHypothesisEngine f(cfg);
    add_tenki(f, 0.3);
    EXPECT_EQ(f.Suggested("てんき").size(), 2u);
  }
  cfg.typo_correction_mode = "aggressive";
  for (const double value : {1.5, 1.0}) {
    SCOPED_TRACE(value);
    TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}});
    add_tenki(f, value);
    LearnDenki(f, 8);
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
    ASSERT_FALSE(result.candidates.empty());
    EXPECT_EQ(result.candidates.front().surface, value == 1.0 ? "電気" : "天気");
  }
}

// Section 12.10 (DEV-2235): s1_strength is the strongest of the typed reading's words that write
// the first candidate. A weak user word listed before a strong mined word of the same surface
// does not let a confident pattern lead.
TEST(EngineTypoCorrectionTest, TheStrongestTypedWordOfTheFirstSurfaceHoldsTheLead) {
  ScopedTempDirectory auto_temp;
  azookey::learning::AutoWordStore auto_words(auto_temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());
  ASSERT_TRUE(auto_words.Observe("天気", "てんき", kNowBase, 1, true));
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  cfg.auto_word_default_score = 1.5;
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"でんき", "電気"}});
  f.engine->SetAutoWordStore(&auto_words);
  azookey::learning::UserWord tenki;
  tenki.word = "天気";
  tenki.ruby = "てんき";
  tenki.value = 0.3;
  ASSERT_TRUE(f.engine->AddUserWord(tenki));
  LearnDenki(f, 8);
  const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
  ASSERT_FALSE(result.candidates.empty());
  EXPECT_EQ(result.candidates.front().surface, "天気");
}

namespace {
// What a conversion of a reading asked for.
struct SeenConversion {
  uint32_t max_candidates{};
  std::string instruction_profile;
};

// Converts the readings of its table and answers any other reading with nothing. `seen`, when
// given, keeps what the last conversion of each reading asked for.
class ReadingTableConverter final : public azookey::core::IConverter {
 public:
  explicit ReadingTableConverter(std::map<std::string, std::string> table,
                                 std::map<std::string, SeenConversion>* seen = nullptr)
      : table_(std::move(table)), seen_(seen) {}
  std::vector<azookey::core::Candidate> Convert(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    if (seen_) (*seen_)[kana] = {context.max_candidates, context.instruction_profile};
    const auto at = table_.find(kana);
    if (at == table_.end()) return {};
    return {{at->second, kana, 1.0, azookey::core::CandidateSource::SystemDictionary, "dict"}};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string&, const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

 private:
  std::map<std::string, std::string> table_;
  std::map<std::string, SeenConversion>* seen_;
};
}  // namespace

// Section 12.16 (DEV-2235): without a candidate of the conversion the frame starts at the front,
// and its first word there is the one converted again.
TEST(EngineTypoCorrectionTest, WithoutAConversionCandidateTheFrontWordIsConvertedAgain) {
  azookey::host::EngineConfig cfg;
  const std::map<std::string, std::string> table = {{"でんき", "電機製品"}, {"てんぎ", "天儀式"}};
  cfg.typo_correction_mode = "off";
  {
    TypoHypothesisEngine f(cfg, std::make_unique<ReadingTableConverter>(table));
    ASSERT_TRUE(f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr).candidates.empty());
  }
  cfg.typo_correction_mode = "rank";
  TypoHypothesisEngine f(cfg, std::make_unique<ReadingTableConverter>(table));
  const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
  ASSERT_EQ(result.candidates.size(), 3u);
  const auto& added = result.candidates[0];
  const auto& head = result.candidates[1];
  EXPECT_EQ(head.surface, head.reading == "でんき" ? "電気" : "転義");
  EXPECT_EQ(added.surface, head.reading == "でんき" ? "電機製品" : "天儀式");
  EXPECT_EQ(added.reading, head.reading);
  EXPECT_EQ(added.debug_info, "typo-correction");
  EXPECT_EQ(result.candidates[2].debug_info, "typo-correction");
  EXPECT_NE(result.candidates[2].reading, head.reading);
}

// Section 12.16 (DEV-2406): the converter has no candidate for でんき, so the lead's reconversion
// fails and withdraws the lead like a kana-only one. Without a candidate of the conversion, a
// reconverted lead still leads with the dictionary word after it, and a withdrawn lead's
// dictionary word stays at the front but is no longer the first correction. A reconversion that
// writes another reading's word (転義 of てんぎ) leads and that word is shown once. In every case
// the frame's head is not converted again.
TEST(EngineTypoCorrectionTest, AnAggressiveLeadsReconversionWithAndWithoutAConversionCandidate) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  struct Case {
    std::map<std::string, std::string> table;
    std::vector<std::string> expected;
    std::vector<std::pair<std::string, bool>> words;
  };
  const std::vector<Case> cases = {
      {{{"てんき", "天気"}, {"てんぎ", "天儀"}}, {"天気", "電気", "転義"}, {{"電気", false}}},
      {{{"でんき", "電機"}, {"てんぎ", "天儀"}},
       {"電機", "電気", "転義"},
       {{"電機", true}, {"電気", false}}},
      {{{"てんぎ", "天儀"}}, {"電気", "転義"}, {{"電気", false}}},
      {{{"てんき", "天気"}, {"でんき", "転義"}, {"てんぎ", "天儀"}},
       {"転義", "天気", "電気"},
       {{"転義", true}, {"電気", false}}},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.expected.front() + "," + std::to_string(c.table.size()));
    TypoHypothesisEngine f(cfg, std::make_unique<ReadingTableConverter>(c.table));
    LearnDenki(f, 8);
    azookey::host::MixedConversionOptions options;
    options.capture_typo_words = true;
    const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr, 0, false,
                                                    nullptr, nullptr, &options);
    std::vector<std::string> surfaces;
    for (const auto& candidate : result.candidates) surfaces.push_back(candidate.surface);
    EXPECT_EQ(surfaces, c.expected);
    std::vector<std::pair<std::string, bool>> words;
    for (const auto& word : result.typo_words)
      if (word.reading == "でんき") words.emplace_back(word.surface, word.first);
    std::sort(words.begin(), words.end());
    EXPECT_EQ(words, c.words);
  }
}

// Section 12.16 (DEV-2406): the lead's reconversion writes 転機, the typed reading's second
// conversion candidate, so the lead withdraws as when it writes the first: committing 転機 means
// てんき, not an accept of the correction. 転機 stays where the conversion put it, under てんき and
// shown once, and no correction word is the first.
TEST(EngineTypoCorrectionTest,
     AnAggressiveLeadsReconversionToAConversionCandidateWithdrawsTheLead) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "aggressive";
  TypoHypothesisEngine f(
      cfg, {{"てんき", "天気"}, {"てんき", "転機"}, {"でんき", "転機"}, {"てんぎ", "天儀"}});
  LearnDenki(f, 8);
  azookey::host::MixedConversionOptions options;
  options.capture_typo_words = true;
  const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr, 0, false,
                                                  nullptr, nullptr, &options);
  std::vector<std::string> surfaces;
  for (const auto& candidate : result.candidates) surfaces.push_back(candidate.surface);
  EXPECT_EQ(std::count(surfaces.begin(), surfaces.end(), "転機"), 1);
  const std::vector<std::string> expected = {"天気", "電気", "転義", "転機"};
  ASSERT_GE(surfaces.size(), expected.size());
  surfaces.resize(expected.size());
  EXPECT_EQ(surfaces, expected);
  EXPECT_NE(result.candidates[0].debug_info, "typo-correction");
  EXPECT_EQ(result.candidates[1].reading, "でんき");
  EXPECT_EQ(result.candidates[3].reading, "てんき");
  EXPECT_FALSE(result.typo_words.empty());
  EXPECT_TRUE(std::none_of(result.typo_words.begin(), result.typo_words.end(),
                           [](const auto& word) { return word.first; }));
}

// Section 12.16 (DEV-2234): the reconversion reads only the first candidate, so it asks for one,
// under the instruction profile the conversion of the typed reading used.
TEST(EngineTypoCorrectionTest, TheReconversionAsksForOneCandidateUnderTheConversionsProfile) {
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  std::map<std::string, SeenConversion> seen;
  TypoHypothesisEngine f(
      cfg,
      std::make_unique<ReadingTableConverter>(
          std::map<std::string, std::string>{{"でんき", "電機製品"}, {"てんぎ", "天儀式"}}, &seen));
  f.engine->SetBenchInstructionProfile("formal");
  const auto result = f.engine->QueryCandidatesEx("てんき", "", kNowBase, nullptr);
  ASSERT_GE(result.candidates.size(), 2u);
  const auto& reconverted = result.candidates[0].reading;
  ASSERT_EQ(seen.count(reconverted), 1u);
  EXPECT_EQ(seen[reconverted].max_candidates, 1u);
  EXPECT_EQ(seen[reconverted].instruction_profile, "formal");
  ASSERT_EQ(seen.count("てんき"), 1u);
  EXPECT_EQ(seen["てんき"].instruction_profile, "formal");
}

// Section 12.16 (DEV-2235): the result's decode statistics are the conversion's of the reading
// itself (here the mock's deadline cut-off of ちゅうだん), not those of the frame's reconversion
// of ちゅうたん, which replace the engine's last decode statistics.
TEST(EngineTypoCorrectionTest, TheResultKeepsTheConversionsDecodeStatsOverTheReconversions) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  TypoHypothesisEngine f(cfg);
  azookey::learning::UserWord chutan;
  chutan.word = "中短";
  chutan.ruby = "ちゅうたん";
  ASSERT_TRUE(f.engine->AddUserWord(chutan));
  const std::string model_path = TempPath("azookey_typo_reconversion_stats_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(f.engine->LoadModelWithResult(options).ok);

  const auto result = f.engine->QueryCandidatesEx("ちゅうだん", "", kNowBase, nullptr);
  EXPECT_TRUE(std::any_of(result.candidates.begin(), result.candidates.end(),
                          [](const azookey::core::Candidate& c) {
                            return c.debug_info == "typo-correction" && c.reading == "ちゅうたん";
                          }));
  EXPECT_TRUE(result.model_deadline_exceeded);
  ASSERT_TRUE(result.model_decode_stats.has_value());
  EXPECT_TRUE(result.model_decode_stats->deadline_exceeded);
  const auto reconverted = f.engine->last_zenzai_decode_stats();
  EXPECT_FALSE(reconverted.has_value() && reconverted->deadline_exceeded);
  std::remove(model_path.c_str());
}

// Section 12.16 (DEV-2235): a reconversion Zenzai answers with its fallback's candidates (here
// zenzai-degraded, the mock generating nothing for ちゅうたん) is a failed one, so the frame stays
// as it is instead of the fallback's 注単 showing under the correction's mark.
TEST(EngineTypoCorrectionTest, AReconversionZenzaiAnswersWithItsFallbackLeavesTheFrame) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  TypoHypothesisEngine f(cfg, {{"てんき", "天気"}, {"ちゅうたん", "注単"}});
  azookey::learning::UserWord chutan;
  chutan.word = "中短";
  chutan.ruby = "ちゅうたん";
  ASSERT_TRUE(f.engine->AddUserWord(chutan));
  const std::string model_path = TempPath("azookey_typo_reconversion_fallback_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(f.engine->LoadModelWithResult(options).ok);

  const auto result = f.engine->QueryCandidatesEx("ちゅうだん", "", kNowBase, nullptr);
  EXPECT_TRUE(std::any_of(result.candidates.begin(), result.candidates.end(),
                          [](const azookey::core::Candidate& c) {
                            return c.debug_info == "typo-correction" && c.surface == "中短";
                          }));
  EXPECT_TRUE(std::none_of(result.candidates.begin(), result.candidates.end(),
                           [](const azookey::core::Candidate& c) { return c.surface == "注単"; }));
  std::remove(model_path.c_str());
}

// Section 12.16 (DEV-2234): a reconversion whose single beam the deadline cut short (the mock's
// ちゅうだん, an unfinished 日本語) is a failed one, so the frame keeps the user's 中断 alone under
// the correction's mark.
TEST(EngineTypoCorrectionTest, AReconversionTheDeadlineCutShortLeavesTheFrame) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  TypoHypothesisEngine f(cfg);
  azookey::learning::UserWord chudan;
  chudan.word = "中断";
  chudan.ruby = "ちゅうだん";
  ASSERT_TRUE(f.engine->AddUserWord(chudan));
  const std::string model_path = TempPath("azookey_typo_reconversion_unfinished_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(f.engine->LoadModelWithResult(options).ok);

  const auto result = f.engine->QueryCandidatesEx("ちゅうたん", "", kNowBase, nullptr);
  EXPECT_TRUE(std::any_of(result.candidates.begin(), result.candidates.end(),
                          [](const azookey::core::Candidate& c) {
                            return c.debug_info == "typo-correction" && c.surface == "中断";
                          }));
  EXPECT_TRUE(std::none_of(result.candidates.begin(), result.candidates.end(),
                           [](const azookey::core::Candidate& c) {
                             return c.debug_info == "typo-correction" && c.surface != "中断";
                           }));
  std::remove(model_path.c_str());
}

// ---- M36-A: new word mining ----

TEST(EngineAutoWordMiningTest, RepeatedCommitsOfAnUnknownWordAccumulateAsPending) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = true;
  cfg.auto_word_auto_register = false;
  cfg.auto_word_min_count = 3;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"きしゃ", "汽車"}}), store, cfg);
  engine->SetAutoWordStore(&auto_words);

  // Commit() feeds the converter's own Learn(), so without the
  // dictionary-vs-learned distinction the second commit would look "known" and
  // the count would stop at one.
  for (int i = 0; i < 3; ++i) {
    engine->CommitObservation("あずきー", "アズーキー", kNowBase + static_cast<uint64_t>(i));
  }
  const auto pending = auto_words.ListByState(azookey::learning::AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].surface, "アズーキー");
  EXPECT_EQ(pending[0].reading, "あずきー");
  EXPECT_EQ(pending[0].count, 3u);
  // registrationMode "confirm": reaching the threshold does not confirm it.
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Confirmed).size(), 0u);
}

TEST(EngineAutoWordMiningTest, AutoModeConfirmsAtTheThreshold) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = true;
  cfg.auto_word_auto_register = true;
  cfg.auto_word_min_count = 2;
  auto engine = MakeEngine(store, cfg);
  engine->SetAutoWordStore(&auto_words);

  engine->CommitObservation("あずきー", "アズーキー", kNowBase);
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Confirmed).size(), 0u);
  engine->CommitObservation("あずきー", "アズーキー", kNowBase + 1);
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Confirmed).size(), 1u);
}

TEST(EngineAutoWordMiningTest, KnownWordsAndNoisyShapesAreNotMined) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());
  azookey::learning::UserDictionary user_dict(temp.File("userdict.json"),
                                              &azookey::learning::test::Crypto());
  azookey::learning::UserWord registered;
  registered.word = "azooKey社";
  registered.ruby = "あずきーしゃ";
  user_dict.Add(registered);

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = true;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"きしゃ", "汽車"}}), store, cfg);
  engine->SetUserDictionary(&user_dict);
  engine->SetAutoWordStore(&auto_words);

  engine->CommitObservation("きしゃ", "汽車", kNowBase);             // in the dictionary
  engine->CommitObservation("あずきーしゃ", "azooKey社", kNowBase);  // in the user dictionary
  engine->CommitObservation("あ", "亜", kNowBase);                   // one code point
  engine->CommitObservation("", "なぞ", kNowBase);                   // no reading
  engine->CommitObservation("あいう", "あいう", kNowBase);           // nothing converted
  engine->CommitObservation("にせんにじゅう", "2020年", kNowBase);   // contains digits
  engine->CommitObservation("ゆーあーるえる", "http", kNowBase);     // ASCII only
  engine->CommitObservation("かっこ", "「」", kNowBase);             // punctuation only
  engine->CommitObservation("abc", "エービーシー", kNowBase);        // reading is not kana

  EXPECT_EQ(auto_words.Size(), 0u);
}

TEST(EngineAutoWordMiningTest, MiningDisabledAndNoStoreAreBothNoOps) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = false;
  auto engine = MakeEngine(store, cfg);
  engine->SetAutoWordStore(&auto_words);
  engine->CommitObservation("あずきー", "アズーキー", kNowBase);
  EXPECT_EQ(auto_words.Size(), 0u);
  engine.reset();  // One engine at a time owns the learning store.

  // No store at all must not crash the commit path.
  azookey::host::EngineConfig enabled;
  enabled.auto_word_mining_enabled = true;
  auto storeless = MakeEngine(store, enabled);
  EXPECT_TRUE(storeless->CommitObservation("あずきー", "アズーキー", kNowBase));
}

TEST(EngineAutoWordMiningTest, DuplicateObservationIdIsNotMinedTwice) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = true;
  auto engine = MakeEngine(store, cfg);
  engine->SetAutoWordStore(&auto_words);

  EXPECT_TRUE(engine->CommitObservation("あずきー", "アズーキー", kNowBase, "obs-1"));
  // A resend after a pipe drop must not inflate the mining count either.
  EXPECT_FALSE(engine->CommitObservation("あずきー", "アズーキー", kNowBase, "obs-1"));
  const auto pending = auto_words.ListByState(azookey::learning::AutoWordState::Pending);
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].count, 1u);
}

TEST(EngineAutoWordMiningTest, ModelBackendStillConsultsTheFallbackLexicon) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = true;
  auto engine =
      MakeEngineWithConverter(MakeConverterWithDictionary({{"きしゃ", "汽車"}}), store, cfg);
  engine->SetAutoWordStore(&auto_words);

  const std::filesystem::path model_file = temp.File("zenzai.gguf");
  WriteMinimalGguf(model_file);
  azookey::host::ModelLoadOptions options;
  options.path = azookey::core::PathToUtf8(model_file);
  options.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(options);
  const auto loaded = engine->LoadModelWithResult(options);
  ASSERT_TRUE(loaded.ok) << loaded.error.value_or("");

  // With Zenzai active, a word the fallback lexicon knows is still known.
  engine->CommitObservation("きしゃ", "汽車", kNowBase);
  EXPECT_EQ(auto_words.Size(), 0u);
  engine->CommitObservation("あずきー", "アズーキー", kNowBase);
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Pending).size(), 1u);
}

// ---- M36-A: injection of confirmed words (spec section 6) ----

namespace {

const azookey::core::Candidate* FindAutoWord(
    const std::vector<azookey::core::Candidate>& candidates, const std::string& surface) {
  const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const auto& c) {
    return c.surface == surface && c.debug_info.find("auto-word") != std::string::npos;
  });
  return it == candidates.end() ? nullptr : &*it;
}

}  // namespace

TEST(EngineAutoWordInjectionTest, ConfirmedWordsAreInjectedAndPendingWordsAreNot) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("azookey_engine_inject_learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("azookey_engine_inject.tsv"),
                                              &azookey::learning::test::Crypto());
  auto_words.Observe("阿頭季", "あずき", kNowBase, 3, false);
  auto_words.Observe("小豆期", "あずき", kNowBase, 3, false);
  ASSERT_TRUE(auto_words.Confirm("阿頭季", "あずき"));

  azookey::host::EngineConfig cfg;
  cfg.auto_word_default_score = 1.25;
  auto engine = MakeEngine(store, cfg);
  engine->SetAutoWordStore(&auto_words);

  const auto candidates = engine->QueryCandidates("あずき", "", kNowBase);
  const auto* confirmed = FindAutoWord(candidates, "阿頭季");
  ASSERT_NE(confirmed, nullptr);
  EXPECT_EQ(confirmed->reading, "あずき");
  EXPECT_EQ(confirmed->source, azookey::core::CandidateSource::UserDictionary);
  // A mined word carries no score of its own, so the configured default applies.
  EXPECT_DOUBLE_EQ(confirmed->score, 1.25);
  EXPECT_EQ(FindAutoWord(candidates, "小豆期"), nullptr);

  // Detaching the store stops the injection.
  engine->SetAutoWordStore(nullptr);
  EXPECT_EQ(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
}

TEST(EngineAutoWordInjectionTest, DictionarySwitchStopsConfirmedWordsAndReenablesWithoutDeletion) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());
  auto_words.Observe("阿頭季", "あずき", kNowBase, 3, false);
  ASSERT_TRUE(auto_words.Confirm("阿頭季", "あずき"));
  azookey::host::EngineConfig config;
  config.dictionary.auto_words_enabled = false;
  auto engine = MakeEngine(store, config);
  engine->SetAutoWordStore(&auto_words);
  EXPECT_EQ(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  EXPECT_EQ(auto_words.LookupConfirmed("あずき").size(), 1u);
  EXPECT_TRUE(engine->config().auto_word_mining_enabled);

  config.dictionary.auto_words_enabled = true;
  engine->ApplyConfig(config);
  EXPECT_NE(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  engine->EnableDictionaryLayer(azookey::learning::LayerId::AutoWords, false);
  EXPECT_EQ(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  engine->EnableDictionaryLayer(azookey::learning::LayerId::AutoWords, true);
  EXPECT_NE(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  config.dictionary.auto_words_enabled = false;
  engine->ApplyConfig(config);
  EXPECT_EQ(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  EXPECT_EQ(auto_words.LookupConfirmed("あずき").size(), 1u);
}

TEST(EngineAutoWordInjectionTest, SettingsReloadAppliesDictionarySwitchesWithoutChangingMining) {
  ScopedTempDirectory temp;
  const auto settings_path = temp.File("settings.json");
  {
    std::ofstream out(settings_path);
    out << R"({"dictionary":{"autoWordsEnabled":false}})";
  }
  azookey::host::SettingsStore settings(settings_path);
  ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());
  auto_words.Observe("阿頭季", "あずき", kNowBase, 3, false);
  ASSERT_TRUE(auto_words.Confirm("阿頭季", "あずき"));
  auto engine =
      MakeEngine(store, azookey::host::ApplyRuntimeSettingsToEngineConfig({}, settings.settings()));
  engine->SetAutoWordStore(&auto_words);
  EXPECT_EQ(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  {
    std::ofstream out(settings_path);
    out << R"({"dictionary":{"autoWordsEnabled":true}})";
  }
  ASSERT_EQ(settings.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  engine->ApplyConfig(
      azookey::host::ApplyRuntimeSettingsToEngineConfig(engine->config(), settings.settings()));
  EXPECT_NE(FindAutoWord(engine->QueryCandidates("あずき", "", kNowBase), "阿頭季"), nullptr);
  EXPECT_TRUE(engine->config().auto_word_mining_enabled);
  EXPECT_FALSE(engine->config().auto_word_auto_register);
}

TEST(EngineAutoWordInjectionTest, ConfirmModeInjectsOnlyAfterApproval) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("azookey_engine_inject_confirm_learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("azookey_engine_inject_confirm.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.auto_word_mining_enabled = true;
  cfg.auto_word_auto_register = false;  // registrationMode "confirm"
  cfg.auto_word_min_count = 2;
  auto engine = MakeEngine(store, cfg);
  engine->SetAutoWordStore(&auto_words);

  for (int i = 0; i < 3; ++i) {
    engine->CommitObservation("あずきー", "アズーキー", kNowBase + static_cast<uint64_t>(i));
  }
  // Past the threshold, still pending, still not injected.
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Pending).size(), 1u);
  EXPECT_EQ(FindAutoWord(engine->QueryCandidates("あずきー", "", kNowBase + 10), "アズーキー"),
            nullptr);

  ASSERT_TRUE(auto_words.Confirm("アズーキー", "あずきー"));
  EXPECT_NE(FindAutoWord(engine->QueryCandidates("あずきー", "", kNowBase + 11), "アズーキー"),
            nullptr);
}

TEST(EngineLearningErasureTest, ForgetPairRestoresDictionaryRankWithoutRestart) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  const auto baseline = engine->QueryCandidates("にほん", "", kNowBase);
  for (int i = 0; i < 8; ++i) engine->CommitObservation("にほん", "二本", kNowBase);
  ASSERT_EQ(engine->QueryCandidates("にほん", "", kNowBase).front().surface, "二本");
  ASSERT_EQ(engine->ForgetLearningPair("にほん", "二本"),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  const auto after = engine->QueryCandidates("にほん", "", kNowBase);
  ASSERT_EQ(after.size(), baseline.size());
  for (size_t i = 0; i < baseline.size(); ++i) {
    EXPECT_EQ(after[i].surface, baseline[i].surface);
    EXPECT_DOUBLE_EQ(after[i].score, baseline[i].score);
  }
}

TEST(EngineLearningErasureTest, ForgetEntryRemovesCorrectionHistoryButKeepsOtherPairs) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  ASSERT_TRUE(engine->CommitCorrection("しんご", "誤語", std::string("新語"), kNowBase));
  ASSERT_TRUE(engine->CommitObservation("べつご", "別語", kNowBase));
  const auto page =
      engine->ListLearningEntries(azookey::host::LearningDataStore::Learning, "新語", 0, 10);
  ASSERT_EQ(page.entries.size(), 1u);
  ASSERT_EQ(engine->ForgetLearningEntry(azookey::host::LearningDataStore::Learning,
                                        page.entries.front().id),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  const auto after = engine->QueryCandidates("しんご", "", kNowBase);
  EXPECT_TRUE(
      std::none_of(after.begin(), after.end(), [](const auto& c) { return c.surface == "新語"; }));
  EXPECT_EQ(engine->QueryCandidates("べつご", "", kNowBase).front().surface, "別語");
}

TEST(EngineLearningErasureTest, ResetRemovesSegmentAndCorrectionHistoryWithoutRestart) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  azookey::ipc::CommitSegmentsObservationRequest request;
  azookey::ipc::ObservedSegment segment;
  segment.reading = "しんご";
  segment.chosen.surface = "新語";
  request.segments.push_back(segment);
  ASSERT_TRUE(engine->CommitSegmentsObservation(request, kNowBase));
  ASSERT_TRUE(engine->CommitCorrection("べつご", "誤語", std::string("別語"), kNowBase));
  ASSERT_EQ(engine->ResetLearningStore(azookey::host::LearningDataStore::Learning),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  for (const auto& reading : {"しんご", "べつご"}) {
    const auto after = engine->QueryCandidates(reading, "", kNowBase);
    EXPECT_TRUE(std::none_of(after.begin(), after.end(), [](const auto& c) {
      return c.surface == "新語" || c.surface == "別語";
    }));
  }
}

TEST(EngineLearningErasureTest, FailedResetKeepsConverterHistory) {
  class FailEncryption final : public azookey::learning::ByteCrypto {
   public:
    bool Encrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override {
      return false;
    }
    bool Decrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override {
      return false;
    }
  } crypto;
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"), &crypto);
  auto engine = MakeEngine(store);
  ASSERT_TRUE(engine->CommitObservation("しんご", "新語", kNowBase));
  const auto before = store.SerializeText();
  ASSERT_EQ(engine->ResetLearningStore(azookey::host::LearningDataStore::Learning),
            azookey::host::InferenceEngine::ResetOutcome::SaveFailed);
  EXPECT_EQ(store.SerializeText(), before);
  EXPECT_EQ(engine->QueryCandidates("しんご", "", kNowBase).front().surface, "新語");
}

TEST(EngineLearningErasureTest, ForgetAndResetWaitForConcurrentCommit) {
  class BlockingCommit final : public azookey::core::IConverter {
   public:
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released{release.get_future().share()};
    std::vector<azookey::core::Candidate> Convert(
        const std::string& reading, const azookey::core::ConversionContext& context) override {
      return converter_.Convert(reading, context);
    }
    std::vector<azookey::core::Candidate> PredictNext(
        const std::string& reading, const azookey::core::ConversionContext& context) override {
      return converter_.PredictNext(reading, context);
    }
    std::vector<azookey::core::Candidate> Correct(
        const std::string& reading, const azookey::core::CorrectionHint& hint,
        const azookey::core::ConversionContext& context) override {
      return converter_.Correct(reading, hint, context);
    }
    void Commit(const azookey::core::Candidate& candidate,
                const azookey::core::ConversionContext& context) override {
      entered.set_value();
      released.wait();
      converter_.Commit(candidate, context);
    }
    void Learn(const std::string& surface, const std::string& reading) override {
      converter_.Learn(surface, reading);
    }
    void Forget(const std::string& reading, const std::string& surface) override {
      converter_.Forget(reading, surface);
    }
    void ResetLearned() override { converter_.ResetLearned(); }

   private:
    azookey::core::SimpleConverter converter_;
  };
  for (const bool reset : {false, true}) {
    ScopedTempDirectory temp;
    azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                           &azookey::learning::test::Crypto());
    auto converter = std::make_unique<BlockingCommit>();
    auto* barrier = converter.get();
    auto entered = barrier->entered.get_future();
    azookey::host::InferenceEngine engine(std::move(converter), &store, {});
    auto commit = std::async(std::launch::async,
                             [&] { return engine.CommitObservation("しんご", "新語", kNowBase); });
    if (entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      barrier->release.set_value();
      commit.wait();
      FAIL() << "Commit did not reach the converter barrier";
    }
    std::promise<void> attempted;
    auto started = attempted.get_future();
    auto erase = std::async(std::launch::async, [&] {
      attempted.set_value();
      return reset ? engine.ResetLearningStore(azookey::host::LearningDataStore::Learning) ==
                         azookey::host::InferenceEngine::ResetOutcome::Reset
                   : engine.ForgetLearningPair("しんご", "新語") ==
                         azookey::host::InferenceEngine::ForgetOutcome::Forgotten;
    });
    const auto erase_started = started.wait_for(std::chrono::seconds(5));
    const auto pending = erase.wait_for(std::chrono::milliseconds(50));
    barrier->release.set_value();
    EXPECT_EQ(erase_started, std::future_status::ready);
    EXPECT_EQ(pending, std::future_status::timeout);
    EXPECT_TRUE(commit.get());
    ASSERT_TRUE(erase.get());
    const auto after = engine.QueryCandidates("しんご", "", kNowBase);
    EXPECT_TRUE(std::none_of(after.begin(), after.end(),
                             [](const auto& c) { return c.surface == "新語"; }));
  }
}

TEST(EngineLearningErasureTest, NewQueriesFinishWhileErasurePersistenceIsBlocked) {
  enum class Operation { ForgetPair, ForgetEntry, Reset };
  for (const auto selected :
       {azookey::host::LearningDataStore::Learning, azookey::host::LearningDataStore::AutoWord}) {
    for (const auto operation : {Operation::ForgetPair, Operation::ForgetEntry, Operation::Reset}) {
      if (selected == azookey::host::LearningDataStore::AutoWord && operation != Operation::Reset) {
        continue;
      }
      for (const bool fail_save : {false, true}) {
        SCOPED_TRACE(static_cast<int>(selected));
        SCOPED_TRACE(static_cast<int>(operation));
        SCOPED_TRACE(fail_save);
        ScopedTempDirectory temp;
        BlockingLearningSaveCrypto crypto;
        azookey::learning::LearningStore store(temp.File("learning.tsv"), &crypto);
        azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"), &crypto);
        store.Observe("しんご", "新語", 0.8, kNowBase);
        ASSERT_TRUE(store.Save());
        auto_words.Observe("新語", "しんご", kNowBase, 1, true);
        ASSERT_TRUE(auto_words.Save());
        azookey::host::EngineConfig config;
        // Include the real LookupConfirmed path while AutoWordStore saves its snapshot.
        config.dictionary.auto_words_enabled = true;
        config.auto_word_mining_enabled = false;
        auto engine = MakeEngine(store, config);
        engine->SetAutoWordStore(&auto_words);
        const auto page =
            engine->ListLearningEntries(azookey::host::LearningDataStore::Learning, "新語", 0, 10);
        ASSERT_EQ(page.entries.size(), 1u);
        const auto entry_id = page.entries.front().id;
        crypto.Arm(fail_save);
        auto erase = std::async(std::launch::async, [&] {
          if (operation == Operation::Reset) {
            return engine->ResetLearningStore(selected) ==
                   (fail_save ? azookey::host::InferenceEngine::ResetOutcome::SaveFailed
                              : azookey::host::InferenceEngine::ResetOutcome::Reset);
          }
          const auto result = operation == Operation::ForgetPair
                                  ? engine->ForgetLearningPair("しんご", "新語")
                                  : engine->ForgetLearningEntry(
                                        azookey::host::LearningDataStore::Learning, entry_id);
          return result == (fail_save ? azookey::host::InferenceEngine::ForgetOutcome::SaveFailed
                                      : azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
        });
        const bool saving = crypto.WaitUntilEntered(std::chrono::seconds(5));
        if (!saving) {
          crypto.Release();
          erase.wait();
          FAIL() << "Erasure did not reach the persistence barrier";
        }
        // These requests start after Save is blocked, rather than merely proving a
        // converter that was already running can finish.
        auto candidates = std::async(
            std::launch::async, [&] { return engine->QueryCandidates("しんご", "", kNowBase); });
        auto predictions = std::async(std::launch::async,
                                      [&] { return engine->QueryPredictions("に", "", kNowBase); });
        const auto candidates_ready = candidates.wait_for(std::chrono::seconds(2));
        const auto predictions_ready = predictions.wait_for(std::chrono::seconds(2));
        crypto.Release();
        // Always release and join before fatal assertions, including regression failures.
        const auto candidate_result = candidates.get();
        const auto prediction_result = predictions.get();
        const bool erasure_matched = erase.get();
        EXPECT_EQ(candidates_ready, std::future_status::ready);
        EXPECT_EQ(predictions_ready, std::future_status::ready);
        EXPECT_FALSE(candidate_result.empty());
        EXPECT_FALSE(prediction_result.empty());
        if (selected == azookey::host::LearningDataStore::AutoWord) {
          EXPECT_TRUE(
              std::any_of(candidate_result.begin(), candidate_result.end(),
                          [](const auto& candidate) { return candidate.surface == "新語"; }));
        }
        EXPECT_TRUE(erasure_matched);
      }
    }
  }
}

TEST(EngineLearningErasureTest, SlowErasureSerializesCommitAndPreservesStoreHistoryAgreement) {
  enum class Operation { ForgetPair, ForgetEntry, Reset };
  for (const auto operation : {Operation::ForgetPair, Operation::ForgetEntry, Operation::Reset}) {
    for (const bool fail_save : {false, true}) {
      SCOPED_TRACE(static_cast<int>(operation));
      SCOPED_TRACE(fail_save);
      ScopedTempDirectory temp;
      BlockingLearningSaveCrypto crypto;
      const auto learning_path = temp.File("learning.tsv");
      azookey::learning::LearningStore store(learning_path, &crypto);
      azookey::host::EngineConfig config;
      config.auto_word_mining_enabled = false;
      config.learning_flush_interval_sec = 3600;
      config.learning_flush_every_n = 1000;
      auto converter = std::make_unique<azookey::core::SimpleConverter>();
      auto* history = converter.get();
      azookey::host::InferenceEngine engine(std::move(converter), &store, config);
      ASSERT_TRUE(engine.CommitObservation("きゅうりれきご", "旧履歴語", kNowBase));
      ASSERT_TRUE(engine.FlushLearningStore());
      const auto before = store.SerializeText();
      const auto page =
          engine.ListLearningEntries(azookey::host::LearningDataStore::Learning, "旧履歴語", 0, 10);
      ASSERT_EQ(page.entries.size(), 1u);
      const auto entry_id = page.entries.front().id;
      crypto.Arm(fail_save);
      auto erase = std::async(std::launch::async, [&] {
        if (operation == Operation::Reset) {
          const auto result = engine.ResetLearningStore(azookey::host::LearningDataStore::Learning);
          return result == (fail_save ? azookey::host::InferenceEngine::ResetOutcome::SaveFailed
                                      : azookey::host::InferenceEngine::ResetOutcome::Reset);
        }
        const auto result =
            operation == Operation::ForgetPair
                ? engine.ForgetLearningPair("きゅうりれきご", "旧履歴語")
                : engine.ForgetLearningEntry(azookey::host::LearningDataStore::Learning, entry_id);
        return result == (fail_save ? azookey::host::InferenceEngine::ForgetOutcome::SaveFailed
                                    : azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
      });
      if (!crypto.WaitUntilEntered(std::chrono::seconds(5))) {
        crypto.Release();
        erase.wait();
        FAIL() << "Erasure did not reach the persistence barrier";
      }
      std::promise<void> attempted;
      auto started = attempted.get_future();
      auto commit = std::async(std::launch::async, [&] {
        attempted.set_value();
        return engine.CommitObservation("しんりれきご", "新履歴語", kNowBase);
      });
      const auto commit_started = started.wait_for(std::chrono::seconds(5));
      const auto commit_pending = commit.wait_for(std::chrono::milliseconds(100));
      crypto.Release();
      const bool erasure_matched = erase.get();
      const bool committed = commit.get();
      EXPECT_EQ(commit_started, std::future_status::ready);
      EXPECT_EQ(commit_pending, std::future_status::timeout);
      ASSERT_TRUE(erasure_matched);
      ASSERT_TRUE(committed);

      azookey::learning::LearningStore expected(temp.File("expected.tsv"), &crypto);
      ASSERT_TRUE(expected.LoadText(before));
      const bool preserve_old = operation == Operation::Reset && fail_save;
      if (!preserve_old) {
        if (operation == Operation::Reset)
          expected.Reset();
        else
          EXPECT_TRUE(expected.Forget("きゅうりれきご", "旧履歴語"));
      }
      expected.ObserveEvent(
          {"しんりれきご", "新履歴語", "", azookey::learning::LearningEventType::Commit,
           azookey::learning::ContextHash("")},
          config.learning_alpha, kNowBase);
      EXPECT_EQ(store.SerializeText(), expected.SerializeText());
      const auto has_history = [&](const std::string& reading, const std::string& surface) {
        const auto result = history->Convert(reading, {});
        return std::any_of(result.begin(), result.end(),
                           [&](const auto& candidate) { return candidate.surface == surface; });
      };
      EXPECT_EQ(has_history("きゅうりれきご", "旧履歴語"), preserve_old);
      EXPECT_TRUE(has_history("しんりれきご", "新履歴語"));
      ASSERT_TRUE(engine.FlushLearningStore());
      azookey::learning::LearningStore reloaded(learning_path, &crypto);
      ASSERT_TRUE(reloaded.LoadReadOnly());
      EXPECT_EQ(reloaded.SerializeText(), expected.SerializeText());
    }
  }
}

TEST(EngineLearningErasureTest, UndoPersistsRejectionWithoutTeachingConverter) {
  ScopedTempDirectory temp;
  const auto learning_path = temp.File("learning.tsv");
  azookey::learning::LearningStore store(learning_path, &azookey::learning::test::Crypto());
  azookey::host::EngineConfig config;
  config.learning_flush_every_n = 1;
  config.learning_flush_interval_sec = 0;
  config.auto_word_mining_enabled = false;
  auto engine = MakeEngine(store, config);
  ASSERT_TRUE(engine->CommitCorrection("とりけしご", "取消語", std::nullopt, kNowBase));
  // Read while the engine is alive: destructor/explicit flush cannot hide a
  // return path that skipped NoteLearningMutationLocked.
  azookey::learning::LearningStore reloaded(learning_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.LoadReadOnly());
  EXPECT_EQ(reloaded.SerializeText(), store.SerializeText());
  const auto* rows = reloaded.Rows("とりけしご", "取消語");
  ASSERT_NE(rows, nullptr);
  ASSERT_EQ(rows->size(), 1u);
  EXPECT_EQ(rows->at("").reject_count, 1u);
  EXPECT_EQ(rows->at("").accept_count, 0u);
  EXPECT_EQ(rows->at("").commit_count, 0u);
  EXPECT_FALSE(store.dirty());
  const auto candidates = engine->QueryCandidates("とりけしご", "", kNowBase);
  EXPECT_TRUE(std::none_of(candidates.begin(), candidates.end(),
                           [](const auto& candidate) { return candidate.surface == "取消語"; }));
}

TEST(EngineLearningErasureTest, ConverterCommitExceptionsStillPersistObservedLearning) {
  class ThrowOnCommit final : public azookey::core::IConverter {
   public:
    std::vector<azookey::core::Candidate> Convert(
        const std::string& reading, const azookey::core::ConversionContext&) override {
      return {{reading, reading, 1.0, azookey::core::CandidateSource::Heuristic, "test"}};
    }
    std::vector<azookey::core::Candidate> PredictNext(
        const std::string& reading, const azookey::core::ConversionContext& context) override {
      return Convert(reading, context);
    }
    std::vector<azookey::core::Candidate> Correct(
        const std::string& reading, const azookey::core::CorrectionHint&,
        const azookey::core::ConversionContext& context) override {
      return Convert(reading, context);
    }
    void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {
      throw std::runtime_error("synthetic converter commit failure");
    }
    void Learn(const std::string&, const std::string&) override {}
  };
  enum class Operation { Observation, Segments, Correction };
  for (const auto operation :
       {Operation::Observation, Operation::Segments, Operation::Correction}) {
    SCOPED_TRACE(static_cast<int>(operation));
    ScopedTempDirectory temp;
    const auto learning_path = temp.File("learning.tsv");
    azookey::learning::LearningStore store(learning_path, &azookey::learning::test::Crypto());
    azookey::host::EngineConfig config;
    config.learning_flush_every_n = 1;
    config.learning_flush_interval_sec = 0;
    config.auto_word_mining_enabled = false;
    azookey::host::InferenceEngine engine(std::make_unique<ThrowOnCommit>(), &store, config);
    const auto invoke = [&] {
      if (operation == Operation::Observation) {
        (void)engine.CommitObservation("しんご", "新語", kNowBase);
      } else if (operation == Operation::Segments) {
        azookey::ipc::CommitSegmentsObservationRequest request;
        azookey::ipc::ObservedSegment segment;
        segment.reading = "しんご";
        segment.chosen.surface = "新語";
        request.segments.push_back(segment);
        (void)engine.CommitSegmentsObservation(request, kNowBase);
      } else {
        (void)engine.CommitCorrection("しんご", "誤語", std::string("新語"), kNowBase);
      }
    };
    EXPECT_THROW(invoke(), std::runtime_error);
    azookey::learning::LearningStore reloaded(learning_path, &azookey::learning::test::Crypto());
    ASSERT_TRUE(reloaded.LoadReadOnly());
    EXPECT_EQ(reloaded.SerializeText(), store.SerializeText());
    const auto* rows = reloaded.Rows("しんご", "新語");
    ASSERT_NE(rows, nullptr);
    ASSERT_EQ(rows->size(), 1u);
    const auto& accepted = rows->at("");
    EXPECT_EQ(accepted.accept_count, operation == Operation::Correction ? 1u : 0u);
    EXPECT_EQ(accepted.commit_count, 1u);
    EXPECT_FALSE(store.dirty());
    if (operation == Operation::Correction) {
      const auto* rejected = reloaded.Rows("しんご", "誤語");
      ASSERT_NE(rejected, nullptr);
      EXPECT_EQ(rejected->at("").reject_count, 1u);
    }
  }
}

TEST(EngineAutoWordTest, TrendingIngestWaitsForFailedResetRollbackAndPreservesBothWords) {
  class FailNextEncryption final : public azookey::learning::ByteCrypto {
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
      return cipher_.Encrypt(plain, cipher);
    }
    bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
      return cipher_.Decrypt(cipher, plain);
    }

   private:
    azookey::learning::test::TestByteCrypto cipher_;
  } crypto;
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"));
  azookey::learning::TypoLearningStore typo_store(temp.File("typos.tsv"), &crypto);
  // A loaded v2 store, so that its reset writes and reaches the encryption barrier.
  ASSERT_EQ(typo_store.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"), &crypto);
  auto_words.Observe("旧語", "きゅうご", kNowBase, 1, true);
  ASSERT_TRUE(auto_words.Save());
  auto engine = MakeEngine(store);
  engine->SetAutoWordStore(&auto_words);
  crypto.fail_next = true;
  auto entered = crypto.entered.get_future();
  auto reset = std::async(std::launch::async, [&] {
    return engine->ResetLearningStore(azookey::host::LearningDataStore::AutoWord);
  });
  const auto reset_entered = entered.wait_for(std::chrono::seconds(5));
  if (reset_entered != std::future_status::ready) {
    crypto.release.set_value();
    reset.wait();
    FAIL() << "Reset did not reach the encryption barrier";
  }
  const std::vector<azookey::learning::AutoWord> words{{"新語", "しんご"}};
  std::promise<void> ingest_started;
  auto started = ingest_started.get_future();
  auto ingest = std::async(std::launch::async, [&] {
    ingest_started.set_value();
    return engine->IngestTrendingWords(words, kNowBase + 1, true);
  });
  const auto ingest_entered = started.wait_for(std::chrono::seconds(5));
  const auto ingest_pending = ingest.wait_for(std::chrono::milliseconds(50));
  crypto.release.set_value();
  EXPECT_EQ(ingest_entered, std::future_status::ready);
  EXPECT_EQ(ingest_pending, std::future_status::timeout);
  EXPECT_EQ(reset.get(), azookey::host::InferenceEngine::ResetOutcome::SaveFailed);
  ASSERT_TRUE(ingest.get());
  EXPECT_EQ(auto_words.LookupConfirmed("きゅうご").size(), 1u);
  EXPECT_EQ(auto_words.LookupConfirmed("しんご").size(), 1u);
  azookey::learning::AutoWordStore reloaded(auto_words.path(), &crypto);
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.SerializeText(), auto_words.SerializeText());

  // Prove the engine boundary is shared independently of AutoWordStore's mutex:
  // a typo reset holds the history gate but leaves the auto-word store unlocked.
  engine->SetTypoStore(&typo_store);
  crypto.entered = std::promise<void>();
  crypto.release = std::promise<void>();
  crypto.released = crypto.release.get_future().share();
  crypto.fail_next = true;
  auto typo_entered = crypto.entered.get_future();
  auto typo_reset = std::async(std::launch::async, [&] {
    return engine->ResetLearningStore(azookey::host::LearningDataStore::Typo);
  });
  if (typo_entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    crypto.release.set_value();
    typo_reset.wait();
    FAIL() << "Typo reset did not reach the encryption barrier";
  }
  std::promise<void> second_started;
  auto second_entered = second_started.get_future();
  auto second_ingest = std::async(std::launch::async, [&] {
    second_started.set_value();
    return engine->IngestTrendingWords(words, kNowBase + 2, true);
  });
  const auto second_attempted = second_entered.wait_for(std::chrono::seconds(5));
  const auto second_pending = second_ingest.wait_for(std::chrono::milliseconds(100));
  crypto.release.set_value();
  EXPECT_EQ(second_attempted, std::future_status::ready);
  EXPECT_EQ(second_pending, std::future_status::timeout);
  EXPECT_EQ(typo_reset.get(), azookey::host::InferenceEngine::ResetOutcome::SaveFailed);
  ASSERT_TRUE(second_ingest.get());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.SerializeText(), auto_words.SerializeText());
}

// DEV-1547: the trending fetcher's generation is rechecked under the engine's history
// lock, so trending disabled and then a reset never leaves the old generation's words,
// whichever of the reset and the ingestion takes the lock first.
TEST(EngineAutoWordTest, TrendingIngestCancelledByDisableNeverSurvivesFollowingReset) {
  class BlockNextEncryption final : public azookey::learning::ByteCrypto {
   public:
    mutable std::atomic<bool> block_next{false};
    mutable std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released{release.get_future().share()};
    bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
      if (block_next.exchange(false)) {
        entered.set_value();
        released.wait();
      }
      return cipher_.Encrypt(plain, cipher);
    }
    bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
      return cipher_.Decrypt(cipher, plain);
    }

   private:
    azookey::learning::test::TestByteCrypto cipher_;
  } crypto;
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"));
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"), &crypto);
  auto engine = MakeEngine(store);
  engine->SetAutoWordStore(&auto_words);
  const std::vector<azookey::learning::AutoWord> words{{"新語", "しんご"}};
  using Outcome = azookey::host::InferenceEngine::TrendingIngestOutcome;

  // Disable and reset before the ingestion reaches the lock: nothing is ingested.
  std::atomic<bool> current{true};
  const auto still_current = [&] { return current.load(); };
  current = false;
  EXPECT_EQ(engine->ResetLearningStore(azookey::host::LearningDataStore::AutoWord),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_EQ(engine->IngestTrendingWords(words, kNowBase, true, still_current), Outcome::Cancelled);
  EXPECT_EQ(auto_words.Size(), 0u);

  // The ingestion passed its check and is in its save when trending is
  // disabled; the reset requested next runs after it and removes the words.
  current = true;
  crypto.block_next = true;
  auto entered = crypto.entered.get_future();
  auto ingest = std::async(std::launch::async, [&] {
    return engine->IngestTrendingWords(words, kNowBase + 1, true, still_current);
  });
  const auto ingest_entered = entered.wait_for(std::chrono::seconds(30));
  current = false;
  auto reset = std::async(std::launch::async, [&] {
    return engine->ResetLearningStore(azookey::host::LearningDataStore::AutoWord);
  });
  crypto.release.set_value();
  EXPECT_EQ(ingest_entered, std::future_status::ready);
  EXPECT_EQ(ingest.get(), Outcome::Saved);
  EXPECT_EQ(reset.get(), azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_TRUE(auto_words.LookupConfirmed("しんご").empty());
  azookey::learning::AutoWordStore reloaded(auto_words.path(), &crypto);
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.Size(), 0u);
}

TEST(EngineAutoWordTest, TrendingIngestRejectsUnavailableAndUnreadableStores) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"));
  const azookey::learning::test::TestByteCrypto crypto;
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"), &crypto);
  auto engine = MakeEngine(store);
  const std::vector<azookey::learning::AutoWord> words{{"新語", "しんご"}};
  EXPECT_FALSE(engine->IngestTrendingWords(words, kNowBase, true));
  const auto encrypted_path = EncryptedPathFor(auto_words.path());
  {
    std::ofstream file(encrypted_path, std::ios::binary);
    ASSERT_TRUE(file.is_open());
    file << "unreadable encrypted data";
  }
  ASSERT_FALSE(auto_words.Load());
  ASSERT_TRUE(auto_words.save_blocked());
  engine->SetAutoWordStore(&auto_words);
  EXPECT_FALSE(engine->IngestTrendingWords(words, kNowBase, true));
  EXPECT_EQ(auto_words.Size(), 0u);
  std::ifstream file(encrypted_path, std::ios::binary);
  std::string preserved;
  std::getline(file, preserved);
  EXPECT_EQ(preserved, "unreadable encrypted data");
}

TEST(EngineAutoWordTest, TrendingIngestSaveFailureRetainsWordsForRetry) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("learning.tsv"));
  const auto blocked_parent = temp.File("blocked");
  {
    std::ofstream file(blocked_parent);
    ASSERT_TRUE(file.is_open());
    file << "block directory creation";
  }
  const azookey::learning::test::TestByteCrypto crypto;
  azookey::learning::AutoWordStore auto_words(
      std::filesystem::path(blocked_parent) / "auto_words.tsv", &crypto);
  auto engine = MakeEngine(store);
  engine->SetAutoWordStore(&auto_words);
  const std::vector<azookey::learning::AutoWord> words{{"新語", "しんご"}};
  EXPECT_FALSE(engine->IngestTrendingWords(words, kNowBase, true));
  EXPECT_EQ(auto_words.LookupConfirmed("しんご").size(), 1u);
  ASSERT_TRUE(std::filesystem::remove(blocked_parent));
  ASSERT_TRUE(std::filesystem::create_directory(blocked_parent));
  ASSERT_TRUE(engine->IngestTrendingWords(words, kNowBase + 1, true));
  azookey::learning::AutoWordStore reloaded(auto_words.path(), &crypto);
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.SerializeText(), auto_words.SerializeText());
}

TEST(EngineTypoCorrectionTest, ApplyConfigCarriesTheTypoAndMiningSettings) {
  ScopedTempDirectory temp;
  azookey::learning::LearningStore store(temp.File("azookey_engine_applyconfig_learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(temp.File("azookey_engine_applyconfig_typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(kNowBase).mode, azookey::learning::TypoLearningMode::V2);
  azookey::learning::AutoWordStore auto_words(temp.File("azookey_engine_applyconfig_words.tsv"),
                                              &azookey::learning::test::Crypto());

  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "suggest";
  cfg.auto_word_mining_enabled = true;
  auto engine = MakeEngine(store, cfg);
  engine->SetTypoStore(&typo);
  engine->SetAutoWordStore(&auto_words);

  // UpdateConfig goes through ApplyConfig, which copies field by field. A field
  // it forgets would leave the setting effective only until the next restart.
  auto updated = engine->config();
  updated.typo_correction_mode = "off";
  updated.typo_min_count = 9;
  updated.typo_max_reading_hypotheses = 5;
  updated.typo_min_confidence_for_ranking = 0.6;
  updated.typo_min_confidence_for_top_candidate = 0.8;
  updated.typo_record_app_name = true;
  updated.typo_hypothesis_max_reading = 7;
  updated.typo_hypothesis_max_keys = 14;
  updated.auto_word_mining_enabled = false;
  updated.auto_word_auto_register = true;
  updated.auto_word_min_count = 11;
  engine->ApplyConfig(updated);

  const auto applied = engine->config();
  EXPECT_EQ(applied.typo_correction_mode, "off");
  EXPECT_EQ(applied.typo_min_count, 9u);
  EXPECT_EQ(applied.typo_max_reading_hypotheses, 5u);
  EXPECT_DOUBLE_EQ(applied.typo_min_confidence_for_ranking, 0.6);
  EXPECT_DOUBLE_EQ(applied.typo_min_confidence_for_top_candidate, 0.8);
  EXPECT_TRUE(applied.typo_record_app_name);
  EXPECT_EQ(applied.typo_hypothesis_max_reading, 7u);
  EXPECT_EQ(applied.typo_hypothesis_max_keys, 14u);
  EXPECT_FALSE(applied.auto_word_mining_enabled);
  EXPECT_TRUE(applied.auto_word_auto_register);
  EXPECT_EQ(applied.auto_word_min_count, 11u);

  // And the new values actually take effect.
  EXPECT_FALSE(engine->ObserveTypo("こんちには", "こんにちは", kNowBase));
  engine->CommitObservation("あずきー", "アズーキー", kNowBase);
  EXPECT_EQ(auto_words.Size(), 0u);
}

// M47 section 8.5.1: the engine drives the model rows of the health machine
// from its own load outcomes.
TEST(InferenceEngineTest, ModelLoadOutcomesDriveTheHealthState) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }
  const std::string lpath = TempPath("azookey_host_engine_health_state.tsv");
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  azookey::host::ModelLoadOptions missing;
  missing.path = TempPath("azookey_host_engine_health_missing.gguf");
  std::remove(missing.path.c_str());
  missing.backend = azookey::host::BackendKind::Cpu;
  EXPECT_FALSE(engine->LoadModelWithResult(missing).ok);
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::DegradedModel);
  EXPECT_EQ(engine->health_snapshot().health_state, azookey::host::HealthState::DegradedModel);

  // Accepted, then failed again: back to DegradedModel through RecoveringModel.
  EXPECT_FALSE(engine->LoadModelWithResult(missing).ok);
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::DegradedModel);

  const std::string model_path = TempPath("azookey_host_engine_health_model.gguf");
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions valid;
  valid.path = model_path;
  valid.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(valid);
  std::optional<azookey::host::HealthState> during_load;
  valid.before_probe_for_tests = [&] { during_load = engine->health_state(); };
  ASSERT_TRUE(engine->LoadModelWithResult(valid).ok);
  EXPECT_EQ(during_load, azookey::host::HealthState::RecoveringModel);
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  // With a model serving, a failed swap keeps it and is not a degradation.
  EXPECT_FALSE(engine->LoadModelWithResult(missing).ok);
  EXPECT_TRUE(engine->model_loaded());
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  engine.reset();
  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

// A SafeMode that begins while the GGUF is being loaded, after the check at the
// start of the load, still keeps the loaded model from going live.
TEST(InferenceEngineTest, SafeModeEnteredDuringALoadDiscardsTheModel) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }
  const std::string lpath = TempPath("azookey_host_engine_health_safe_mode_race.tsv");
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);

  const std::string model_path = TempPath("azookey_host_engine_health_safe_mode_race.gguf");
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.backend = azookey::host::BackendKind::Cpu;
  EnableMockZenzaiCandidatesForTests(options);
  options.before_load_for_tests = [&](azookey::host::BackendKind) {
    engine->RestoreHealthState(azookey::host::HealthState::SafeMode);
  };

  const auto result = engine->LoadModelWithResult(options);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.error, "safe_mode");
  EXPECT_FALSE(engine->model_loaded());
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::SafeMode);

  engine.reset();
  std::remove(model_path.c_str());
  RemoveProtectedStoreFile(lpath);
}

TEST(InferenceEngineTest, SafeModeIsNotLeftByModelEvents) {
  const std::string lpath = TempPath("azookey_host_engine_health_safe_mode.tsv");
  RemoveProtectedStoreFile(lpath);
  azookey::learning::LearningStore store(lpath, &azookey::learning::test::Crypto());
  auto engine = MakeEngine(store);
  ASSERT_TRUE(engine->ApplyHealthEvent(azookey::host::HealthEvent::CrashLoopDetected));
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::SafeMode);

  azookey::host::ModelLoadOptions missing;
  missing.path = TempPath("azookey_host_engine_health_safe_missing.gguf");
  std::remove(missing.path.c_str());
  // Refused before any probe: SafeMode runs no model, whichever caller asks.
  const auto refused = engine->LoadModelWithResult(missing);
  EXPECT_FALSE(refused.ok);
  EXPECT_EQ(refused.error, "safe_mode");
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::SafeMode);
  EXPECT_FALSE(engine->ApplyHealthEvent(azookey::host::HealthEvent::ModelLoadConfirmed));

  engine->RestoreHealthState(azookey::host::HealthState::SafeMode);
  EXPECT_TRUE(engine->ApplyHealthEvent(azookey::host::HealthEvent::SafeModeCleared));
  EXPECT_EQ(engine->health_state(), azookey::host::HealthState::Healthy);

  engine.reset();
  RemoveProtectedStoreFile(lpath);
}

// M54: the scorer stays behind an internal switch. Three commits lift a 2.0
// candidate by 2.4 under the M7 reranker (to 4.4, first) but only by log(4)
// under UserLearningScorer (to 3.39, still below 4.0).
TEST(InferenceEngineTest, UserLearningScorerRanksOnlyWhenSwitchedOn) {
  const auto rank = [](bool scorer_enabled, const char* file) {
    const std::string path = TempPath(file);
    RemoveProtectedStoreFile(path);
    azookey::learning::LearningStore store(path, &azookey::learning::test::Crypto());
    azookey::host::EngineConfig config;
    config.user_learning_scorer_enabled = scorer_enabled;
    config.learning_min_weight = 0.0;
    azookey::host::InferenceEngine engine(std::make_unique<ContextCapturingConverter>(), &store,
                                          config);
    for (int i = 1; i <= 3; ++i) engine.CommitObservation("かな", "候補3", kNowBase + i);
    auto candidates = engine.QueryCandidates("かな", "", kNowBase + 3);
    engine.FlushLearningStore();
    RemoveProtectedStoreFile(path);
    return candidates;
  };

  EXPECT_FALSE(azookey::host::EngineConfig{}.user_learning_scorer_enabled);
  const auto legacy = rank(false, "azookey_host_engine_scorer_off.tsv");
  ASSERT_FALSE(legacy.empty());
  EXPECT_EQ(legacy.front().surface, "候補3");
  const auto scored = rank(true, "azookey_host_engine_scorer_on.tsv");
  ASSERT_FALSE(scored.empty());
  EXPECT_EQ(scored.front().surface, "候補1");
}

// DEV-1584 (inline-english-candidate-spec section 4.8): a confirmed M36 word
// that is an English word joins the English dictionary.
class EngineConfirmedEnglishWordTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tsv_ = std::filesystem::path(temp_.File("english-words.tsv"));
    std::ofstream(tsv_, std::ios::binary) << "apple\t50\n";
    cfg_.english.dictionary_enabled = true;
    cfg_.english.dictionary_path = tsv_.string();
    engine_ = MakeEngine(store_, cfg_);
    engine_->SetAutoWordStore(&auto_words_);
  }

  std::vector<azookey::host::EnglishDictionaryEntry> Lookup(const std::string& key) {
    // A fresh store reads what reached the files.
    return azookey::host::EnglishDictionaryStore(tsv_).Lookup(key);
  }

  ScopedTempDirectory temp_;
  std::filesystem::path tsv_;
  azookey::learning::LearningStore store_{temp_.File("learning.tsv"),
                                          &azookey::learning::test::Crypto()};
  azookey::learning::AutoWordStore auto_words_{temp_.File("auto_words.tsv"),
                                               &azookey::learning::test::Crypto()};
  azookey::host::EngineConfig cfg_;
  std::unique_ptr<azookey::host::InferenceEngine> engine_;
};

// DEV-1740 (inline-english-candidate-spec section 4.5): with the default path
// and neither its TSV nor its .bin in the user folder, the Host reads the TSV
// the MSI puts in <install>\data and keeps its own files beside the default
// path under english-words.bundled.*, never beside the bundled TSV.
TEST(EngineBundledEnglishDictionaryTest, DefaultPathFallsBackToTheBundledTsv) {
  ScopedTempDirectory temp;
  const auto install = std::filesystem::path(temp.File("install")) / "data";
  const auto user = std::filesystem::path(temp.File("user")) / "dict";
  std::filesystem::create_directories(install);
  const auto bundled = install / "english-words.tsv";
  std::ofstream(bundled, std::ios::binary) << "apple\t50\nGitHub\t40\tproper\n";
  const auto default_path = (user / "english-words.tsv").string();

  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::host::EngineConfig cfg;
  cfg.english.dictionary_enabled = true;
  cfg.english.dictionary_path = default_path;
  auto engine = MakeEngine(store, cfg);
  engine->SetBundledEnglishDictionaryForTests(bundled, default_path);

  ASSERT_EQ(engine->LookupEnglishDictionary("apple").size(), 1u);
  EXPECT_EQ(engine->LookupEnglishDictionary("github").front().surface, "GitHub");
  EXPECT_TRUE(std::filesystem::exists(user / "english-words.bundled.bin"));
  EXPECT_FALSE(std::filesystem::exists(user / "english-words.bin"));
  EXPECT_FALSE(std::filesystem::exists(user / "english-words.tsv"));
  // Nothing is written beside the bundled TSV (Program Files is read-only).
  size_t install_files = 0;
  for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(install))
    ++install_files;
  EXPECT_EQ(install_files, 1u);

  // An upgrade replaces the bundled TSV: its new words are read.
  std::ofstream(bundled, std::ios::binary | std::ios::trunc) << "kotlin\t30\n";
  std::filesystem::last_write_time(
      bundled, std::filesystem::last_write_time(bundled) + std::chrono::hours(1));
  EXPECT_EQ(engine->LookupEnglishDictionary("kotlin").size(), 1u);
  EXPECT_TRUE(engine->LookupEnglishDictionary("apple").empty());

  // The user's own TSV wins over the bundled one.
  std::ofstream(user / "english-words.tsv", std::ios::binary) << "rust\t20\n";
  EXPECT_EQ(engine->LookupEnglishDictionary("rust").size(), 1u);
  EXPECT_TRUE(engine->LookupEnglishDictionary("kotlin").empty());
}

// Runtime additions made while the bundled TSV is in use go to
// english-words.bundled.*, and a retract or an AutoWord reset reaches them even
// while the user's own dictionary is in use (section 4.5).
TEST(EngineBundledEnglishDictionaryTest, RuntimeAdditionsOnTheBundledSideAreErasedFromEither) {
  ScopedTempDirectory temp;
  const auto install = std::filesystem::path(temp.File("install"));
  const auto user = std::filesystem::path(temp.File("user"));
  std::filesystem::create_directories(install);
  const auto bundled = install / "english-words.tsv";
  std::ofstream(bundled, std::ios::binary) << "apple\t50\n";
  const auto default_path = (user / "english-words.tsv").string();
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore auto_words(temp.File("auto_words.tsv"),
                                              &azookey::learning::test::Crypto());
  azookey::host::EngineConfig cfg;
  cfg.english.dictionary_enabled = true;
  cfg.english.dictionary_path = default_path;
  auto engine = MakeEngine(store, cfg);
  engine->SetAutoWordStore(&auto_words);
  engine->SetBundledEnglishDictionaryForTests(bundled, default_path);

  ASSERT_EQ(engine->LookupEnglishDictionary("apple").size(), 1u);
  ASSERT_TRUE(engine->RegisterConfirmedEnglishWord("Kotlin", "test"));
  EXPECT_EQ(engine->LookupEnglishDictionary("kotlin").size(), 1u);
  EXPECT_TRUE(std::filesystem::exists(user / "english-words.bundled.added.bin"));
  EXPECT_FALSE(std::filesystem::exists(user / "english-words.added.bin"));
  EXPECT_TRUE(engine->RetractRejectedEnglishWord("Kotlin", "test"));
  EXPECT_TRUE(engine->LookupEnglishDictionary("kotlin").empty());
  ASSERT_TRUE(engine->RegisterConfirmedEnglishWord("Kotlin", "test"));
  ASSERT_EQ(engine->LookupEnglishDictionary("kotlin").size(), 1u);

  // The user's own TSV takes over; the reset still erases the bundled side.
  std::ofstream(user / "english-words.tsv", std::ios::binary) << "rust\t20\n";
  ASSERT_EQ(engine->LookupEnglishDictionary("rust").size(), 1u);
  ASSERT_EQ(engine->ResetLearningStore(azookey::host::LearningDataStore::AutoWord),
            azookey::host::InferenceEngine::ResetOutcome::Reset);

  // Without the user's TSV and .bin the bundled TSV is back, without Kotlin.
  std::filesystem::remove(user / "english-words.tsv");
  std::filesystem::remove(user / "english-words.bin");
  EXPECT_EQ(engine->LookupEnglishDictionary("apple").size(), 1u);
  EXPECT_TRUE(engine->LookupEnglishDictionary("kotlin").empty());
}

TEST(EngineBundledEnglishDictionaryTest, OnlyTheDefaultPathWithoutUserFilesFallsBack) {
  ScopedTempDirectory temp;
  const auto install = std::filesystem::path(temp.File("install"));
  const auto user = std::filesystem::path(temp.File("user"));
  std::filesystem::create_directories(install);
  std::filesystem::create_directories(user);
  const auto bundled = install / "english-words.tsv";
  std::ofstream(bundled, std::ios::binary) << "apple\t50\n";
  const auto default_path = (user / "english-words.tsv").string();
  azookey::learning::LearningStore store(temp.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto engine_for = [&](const std::string& configured) {
    azookey::host::EngineConfig cfg;
    cfg.english.dictionary_enabled = true;
    cfg.english.dictionary_path = configured;
    auto engine = MakeEngine(store, cfg);
    engine->SetBundledEnglishDictionaryForTests(bundled, default_path);
    return engine;
  };
  // A path the user set that has no file stays without a dictionary.
  EXPECT_TRUE(engine_for((user / "custom.tsv").string())->LookupEnglishDictionary("apple").empty());

  // A user .bin without a TSV (section 4.5) is the user's dictionary.
  {
    const auto user_tsv = user / "english-words.tsv";
    std::ofstream(user_tsv, std::ios::binary) << "swift\t10\n";
    ASSERT_EQ(azookey::host::EnglishDictionaryStore(user_tsv).Lookup("swift").size(), 1u);
    std::filesystem::remove(user_tsv);
    ASSERT_TRUE(std::filesystem::exists(user / "english-words.bin"));
  }
  const auto with_bin = engine_for(default_path);
  EXPECT_EQ(with_bin->LookupEnglishDictionary("swift").size(), 1u);
  EXPECT_TRUE(with_bin->LookupEnglishDictionary("apple").empty());

  // Without a bundled TSV either, there is no dictionary.
  std::filesystem::remove(user / "english-words.bin");
  std::filesystem::remove(bundled);
  EXPECT_TRUE(engine_for(default_path)->LookupEnglishDictionary("apple").empty());
}

TEST_F(EngineConfirmedEnglishWordTest, OnlyNewAsciiLetterWordsAreUpsertedWithTheLowestFrequency) {
  engine_->RegisterConfirmedEnglishWord("Kotlin", "test");
  const auto kotlin = Lookup("kotlin");
  ASSERT_EQ(kotlin.size(), 1u);
  EXPECT_EQ(kotlin[0].surface, "Kotlin");
  EXPECT_EQ(kotlin[0].frequency, 1u);
  EXPECT_TRUE(
      azookey::host::ReadEnglishJournal(azookey::host::EnglishDictionaryPaths::From(tsv_).journal)
          .has_value());

  // Already in the dictionary: its frequency stays.
  engine_->RegisterConfirmedEnglishWord("apple", "test");
  const auto apple = Lookup("apple");
  ASSERT_EQ(apple.size(), 1u);
  EXPECT_EQ(apple[0].frequency, 50u);

  // Not ASCII letters, or shorter than inlineEnglishMinLength.
  engine_->RegisterConfirmedEnglishWord("C3PO", "test");
  engine_->RegisterConfirmedEnglishWord("Wi-Fi", "test");
  engine_->RegisterConfirmedEnglishWord("X", "test");
  engine_->RegisterConfirmedEnglishWord("アズーキー", "test");
  EXPECT_TRUE(Lookup("c3po").empty());
  EXPECT_TRUE(Lookup("wi-fi").empty());
  EXPECT_TRUE(Lookup("x").empty());
}

TEST_F(EngineConfirmedEnglishWordTest, NothingIsWrittenWhileTheDictionaryIsOff) {
  auto config = engine_->config();
  config.english.dictionary_enabled = false;
  engine_->ApplyConfig(config);
  engine_->RegisterConfirmedEnglishWord("Kotlin", "test");
  EXPECT_TRUE(Lookup("kotlin").empty());
}

// M63 section 6.1: the dictionary alone, under the current config; the
// English learning channel never answers it.
TEST_F(EngineConfirmedEnglishWordTest, LookupEnglishDictionaryReturnsOnlyTheDictionary) {
  azookey::learning::LearningStore english{temp_.File("english.tsv"),
                                           &azookey::learning::test::Crypto()};
  engine_->SetEnglishLearningStore(&english);
  ASSERT_TRUE(engine_->CommitEnglishObservation("apple", "APPLE", 1));
  ASSERT_TRUE(engine_->CommitEnglishObservation("kotlin", "Kotlin", 1));
  const auto apple = engine_->LookupEnglishDictionary("apple");
  ASSERT_EQ(apple.size(), 1u);
  EXPECT_EQ(apple[0].surface, "apple");
  EXPECT_EQ(apple[0].frequency, 50u);
  EXPECT_TRUE(engine_->LookupEnglishDictionary("kotlin").empty());

  auto config = engine_->config();
  config.english.dictionary_enabled = false;
  engine_->ApplyConfig(config);
  EXPECT_TRUE(engine_->LookupEnglishDictionary("apple").empty());

  config.english.dictionary_enabled = true;
  config.english.dictionary_path = temp_.File("missing-english-words.tsv");
  engine_->ApplyConfig(config);
  EXPECT_TRUE(engine_->LookupEnglishDictionary("apple").empty());
  engine_->SetEnglishLearningStore(nullptr);
}

// M63-B: the lattice looks every substring up in one snapshot, nullptr when
// the dictionary is off or missing.
TEST_F(EngineConfirmedEnglishWordTest, WithEnglishDictionaryLooksUpOneSnapshot) {
  const auto surfaces_of = [this](std::string_view key) {
    std::vector<std::string> surfaces;
    bool present = false;
    engine_->WithEnglishDictionary([&](const azookey::host::EnglishDictionary* dictionary) {
      surfaces.clear();
      present = dictionary != nullptr;
      if (!dictionary) return;
      for (auto& entry : dictionary->Lookup(key)) surfaces.push_back(entry.surface);
    });
    return present ? std::optional{surfaces} : std::nullopt;
  };
  EXPECT_EQ(surfaces_of("apple"), std::optional{std::vector<std::string>{"apple"}});
  EXPECT_EQ(surfaces_of("kotlin"), std::optional{std::vector<std::string>{}});

  auto config = engine_->config();
  config.english.dictionary_enabled = false;
  engine_->ApplyConfig(config);
  EXPECT_EQ(surfaces_of("apple"), std::nullopt);

  config.english.dictionary_enabled = true;
  config.english.dictionary_path = temp_.File("missing-english-words.tsv");
  engine_->ApplyConfig(config);
  EXPECT_EQ(surfaces_of("apple"), std::nullopt);
}

TEST_F(EngineConfirmedEnglishWordTest, TrendingAutoPromotionUpsertsTheNewlyConfirmedWords) {
  const std::vector<azookey::learning::AutoWord> words{
      {"Kotlin", "ことりん"}, {"新語", "しんご"}, {"Swift", "すいふと"}};
  // Without auto_promote the words stay pending and nothing is upserted.
  ASSERT_TRUE(engine_->IngestTrendingWords(words, kNowBase, false));
  EXPECT_TRUE(Lookup("kotlin").empty());
  ASSERT_TRUE(engine_->IngestTrendingWords(words, kNowBase + 1, true));
  EXPECT_EQ(Lookup("kotlin").size(), 1u);
  EXPECT_EQ(Lookup("swift").size(), 1u);
}

TEST_F(EngineConfirmedEnglishWordTest, AWordWhoseConfirmationWasNotSavedIsNotUpserted) {
  azookey::learning::test::HeldSaveCrypto crypto;
  azookey::learning::AutoWordStore auto_words(temp_.File("unsaved_words.tsv"), &crypto);
  engine_->SetAutoWordStore(&auto_words);
  crypto.EndOthers(azookey::learning::test::HeldSaveCrypto::End::Fails);
  EXPECT_FALSE(engine_->IngestTrendingWords({{"Kotlin", "ことりん"}}, kNowBase, true));
  EXPECT_TRUE(Lookup("kotlin").empty());
  EXPECT_TRUE(auto_words.dirty());
  engine_->SetAutoWordStore(nullptr);
}

TEST_F(EngineConfirmedEnglishWordTest, TheUpsertIsLoggedWithItsSourceAndResultButNotTheWord) {
  const auto log_dir = std::filesystem::path(temp_.File("english_upsert_logs"));
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = log_dir;
  azookey::logging::RuntimeLogger logger(options);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store_,
                                        cfg_, &logger);
  engine.RegisterConfirmedEnglishWord("Kotlin", "trending");
  std::vector<std::string> records;
  for (const auto& entry : std::filesystem::directory_iterator(log_dir)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path());
    for (std::string line; std::getline(input, line);) {
      if (line.find("\"event\":\"english_dictionary_upsert\"") != std::string::npos) {
        records.push_back(line);
      }
    }
  }
  ASSERT_EQ(records.size(), 1u);
  EXPECT_NE(records[0].find("\"source\":\"trending\""), std::string::npos) << records[0];
  EXPECT_NE(records[0].find("\"result\":\"persisted\""), std::string::npos) << records[0];
  EXPECT_EQ(records[0].find("otlin"), std::string::npos) << records[0];
}

// DEV-1596: forgetting a confirmed word (state rejected) takes back what its
// confirmation added, and leaves a dictionary word of the same name alone.
TEST_F(EngineConfirmedEnglishWordTest, ForgettingAConfirmedWordTakesItBackFromTheDictionary) {
  auto_words_.IngestTrending(
      {{"Kotlin", "ことりん"}, {"Kotlin", "ことりーん"}, {"apple", "あっぷる"}}, kNowBase, true);
  ASSERT_TRUE(auto_words_.Save());
  engine_->RegisterConfirmedEnglishWord("Kotlin", "test");
  engine_->RegisterConfirmedEnglishWord("apple", "test");
  ASSERT_EQ(Lookup("kotlin").size(), 1u);
  const auto page =
      engine_->ListLearningEntries(azookey::host::LearningDataStore::AutoWord, "", 0, 10);
  ASSERT_EQ(page.entries.size(), 3u);
  const auto forget = [&](const std::string& reading) {
    for (const auto& entry : page.entries) {
      if (entry.reading != reading) continue;
      EXPECT_EQ(engine_->ForgetLearningEntry(azookey::host::LearningDataStore::AutoWord, entry.id),
                azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
    }
  };
  // Another reading of the same surface is still Confirmed: the word stays.
  forget("ことりん");
  EXPECT_EQ(Lookup("kotlin").size(), 1u);
  forget("ことりーん");
  forget("あっぷる");
  EXPECT_TRUE(Lookup("kotlin").empty());
  const auto apple = Lookup("apple");
  ASSERT_EQ(apple.size(), 1u);
  EXPECT_EQ(apple[0].frequency, 50u);
}

// DEV-1600: the AutoWord reset erases the dictionary's runtime additions, and
// an upsert for a word confirmed before the reset is cancelled.
TEST_F(EngineConfirmedEnglishWordTest, TheAutoWordResetErasesTheRuntimeAdditions) {
  engine_->RegisterConfirmedEnglishWord("Kotlin", "test");
  const auto epoch = engine_->EnglishRegistrationEpoch();
  ASSERT_EQ(Lookup("kotlin").size(), 1u);
  // Even with the dictionary off, files written while it was on are erased.
  auto config = engine_->config();
  config.english.dictionary_enabled = false;
  engine_->ApplyConfig(config);
  EXPECT_EQ(engine_->ResetLearningStore(azookey::host::LearningDataStore::AutoWord),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_TRUE(Lookup("kotlin").empty());
  EXPECT_EQ(Lookup("apple").size(), 1u);
  EXPECT_FALSE(std::filesystem::exists(azookey::host::EnglishDictionaryPaths::From(tsv_).journal));
  EXPECT_NE(engine_->EnglishRegistrationEpoch(), epoch);

  config.english.dictionary_enabled = true;
  engine_->ApplyConfig(config);
  // No longer Confirmed by the time of the upsert: cancelled.
  EXPECT_TRUE(
      engine_->RegisterConfirmedEnglishWord("Rust", "test", engine_->EnglishRegistrationEpoch()));
  EXPECT_TRUE(Lookup("rust").empty());
  auto_words_.IngestTrending({{"Swift", "すいふと"}}, kNowBase, true);
  // Confirmed before the reset: cancelled. After it: written.
  EXPECT_TRUE(engine_->RegisterConfirmedEnglishWord("Swift", "test", epoch));
  EXPECT_TRUE(Lookup("swift").empty());
  EXPECT_TRUE(
      engine_->RegisterConfirmedEnglishWord("Swift", "test", engine_->EnglishRegistrationEpoch()));
  EXPECT_EQ(Lookup("swift").size(), 1u);
}

TEST_F(EngineConfirmedEnglishWordTest, AResetThatCannotTakeTheWriterLockFails) {
  engine_->RegisterConfirmedEnglishWord("Kotlin", "test");
  ASSERT_EQ(Lookup("kotlin").size(), 1u);
  const auto held = azookey::host::EnglishDictionaryFileLock::Acquire(
      azookey::host::EnglishDictionaryPaths::From(tsv_).lock);
  ASSERT_TRUE(held);
  EXPECT_EQ(engine_->ResetLearningStore(azookey::host::LearningDataStore::AutoWord),
            azookey::host::InferenceEngine::ResetOutcome::SaveFailed);
  EXPECT_EQ(Lookup("kotlin").size(), 1u);
}

// DEV-1597: the startup backfill registers the Confirmed words the dictionary
// lacks, once, within its write bound, and stops when asked.
TEST_F(EngineConfirmedEnglishWordTest, TheBackfillRegistersOnlyMissingConfirmedWords) {
  auto_words_.IngestTrending({{"Kotlin", "ことりん"},
                              {"Swift", "すいふと"},
                              {"Rust", "らすと"},
                              {"apple", "あっぷる"},
                              {"新語", "しんご"}},
                             kNowBase, true);
  // Pending words are not registered.
  auto_words_.IngestTrending({{"Haskell", "はすける"}}, kNowBase, false);
  ASSERT_EQ(auto_words_.ListByState(azookey::learning::AutoWordState::Confirmed).size(), 5u);

  EXPECT_EQ(engine_->BackfillConfirmedEnglishWords([] { return true; }), 0u);
  EXPECT_TRUE(Lookup("kotlin").empty());
  EXPECT_EQ(engine_->BackfillConfirmedEnglishWords({}, 1), 1u);
  EXPECT_EQ(engine_->BackfillConfirmedEnglishWords({}), 2u);
  EXPECT_EQ(Lookup("kotlin").size(), 1u);
  EXPECT_EQ(Lookup("swift").size(), 1u);
  EXPECT_EQ(Lookup("rust").size(), 1u);
  EXPECT_TRUE(Lookup("haskell").empty());
  EXPECT_EQ(Lookup("apple")[0].frequency, 50u);
  // Every word is in the dictionary now: nothing is written again.
  EXPECT_EQ(engine_->BackfillConfirmedEnglishWords({}), 0u);
}

// DEV-1596: a retract whose journal rewrite failed is completed by the next
// backfill, as rejecting the word again changes nothing.
TEST_F(EngineConfirmedEnglishWordTest, TheBackfillCompletesARetractThatFailedMidway) {
  auto_words_.IngestTrending({{"Kotlin", "ことりん"}}, kNowBase, true);
  ASSERT_TRUE(engine_->RegisterConfirmedEnglishWord("Kotlin", "test"));
  ASSERT_TRUE(auto_words_.Reject("Kotlin", "ことりん"));
  {
    azookey::host::EnglishDictionaryStore other(tsv_);
    other.SetWriteHookForTest([](azookey::host::EnglishWriteStep step) {
      return step != azookey::host::EnglishWriteStep::JournalRewriteWritten;
    });
    ASSERT_EQ(other.Retract("Kotlin"), azookey::host::EnglishRetractResult::Failed);
  }
  const auto journal_path = azookey::host::EnglishDictionaryPaths::From(tsv_).journal;
  const auto latest = [&] {
    const auto journal = azookey::host::ReadEnglishJournal(journal_path);
    return journal ? azookey::host::LatestEnglishJournalOp(journal->ops, "kotlin", "Kotlin")
                   : std::nullopt;
  };
  ASSERT_TRUE(latest().has_value());
  EXPECT_EQ(engine_->BackfillConfirmedEnglishWords({}), 1u);
  EXPECT_FALSE(latest().has_value());
  EXPECT_TRUE(Lookup("kotlin").empty());
  EXPECT_EQ(engine_->BackfillConfirmedEnglishWords({}), 0u);
}
