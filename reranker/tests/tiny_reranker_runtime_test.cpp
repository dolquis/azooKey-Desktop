#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "MockTinyRerankerRuntime.h"
#include "azookey/core/PlatformPaths.h"

namespace azookey::reranker {
namespace {

using namespace std::chrono_literals;
using Outcome = TinyRerankOutcome;
using test::MockTinyRerankerRuntime;

// The runtime only stores the stop flag (no atomic notify), so poll it.
void WaitForStop(const std::atomic<bool>& stop) {
  while (!stop.load(std::memory_order_relaxed)) std::this_thread::sleep_for(1ms);
}

constexpr auto kWait = 10s;

class TinyRerankerRuntimeTest : public testing::Test {
 protected:
  void SetUp() override {
    auto base = std::filesystem::temp_directory_path();
    for (int attempt = 0; attempt < 16; ++attempt) {
      const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
      auto path = base / ("azookey_tiny_reranker_" + std::to_string(suffix) + "_" +
                          std::to_string(attempt));
      if (std::filesystem::create_directory(path)) {
        temp_ = std::move(path);
        break;
      }
    }
    ASSERT_FALSE(temp_.empty());
    model_ = temp_ / "model.onnx";
    std::ofstream(model_).put('x');
    config_.enabled = true;
    config_.model_path = core::PathToUtf8(model_);
    runtime_.SetConfig(config_);
  }

  void TearDown() override {
    std::error_code error;
    if (!temp_.empty()) std::filesystem::remove_all(temp_, error);
  }

  void Install(MockTinyRerankerRuntime::Forward forward, std::chrono::milliseconds timeout = 2s) {
    auto mock = std::make_shared<MockTinyRerankerRuntime>(std::move(forward));
    runtime_.SetFactoryForTests([mock](const auto&) { return mock; }, timeout);
    ASSERT_TRUE(runtime_.WaitForLoad(kWait));
  }

  std::filesystem::path temp_;
  std::filesystem::path model_;
  TinyRerankerConfig config_;
  TinyRerankerRuntime runtime_;
};

TEST_F(TinyRerankerRuntimeTest, ResolvesModelPathsInOrderAndDoesNotFallBackFromAnOverride) {
  const auto user = temp_ / "user";
  const auto bundle = temp_ / "bundle";
  ASSERT_TRUE(std::filesystem::create_directory(user));
  ASSERT_TRUE(std::filesystem::create_directory(bundle));
  const auto user_model = user / "tiny_reranker.onnx";
  const auto bundled_model = bundle / "tiny_reranker.onnx";
  std::ofstream(bundled_model).put('x');
  EXPECT_EQ(ResolveTinyRerankerModelPath("", user, bundle), bundled_model);
  std::ofstream(user_model).put('x');
  EXPECT_EQ(ResolveTinyRerankerModelPath("", user, bundle), user_model);
  EXPECT_EQ(ResolveTinyRerankerModelPath(core::PathToUtf8(model_), user, bundle), model_);
  EXPECT_EQ(ResolveTinyRerankerModelPath(core::PathToUtf8(temp_ / "missing"), user, bundle),
            std::nullopt);
}

TEST_F(TinyRerankerRuntimeTest, RelativeOverrideFailsEvenWhenItNamesAnExistingFile) {
  const auto relative = temp_.filename() / "model.onnx";
  ASSERT_FALSE(relative.is_absolute());
  ASSERT_TRUE(std::filesystem::create_directory(relative.parent_path()));
  struct RelativeModelCleanup {
    std::filesystem::path model;
    ~RelativeModelCleanup() {
      std::error_code error;
      std::filesystem::remove(model, error);
      std::filesystem::remove(model.parent_path(), error);
    }
  } cleanup{relative};
  std::ofstream(relative).put('x');
  ASSERT_TRUE(std::filesystem::is_regular_file(relative));
  Install([](auto rows, const auto&) { return std::vector<float>(rows.size(), 1.0f); });
  config_.model_path = core::PathToUtf8(relative);
  runtime_.SetConfig(config_);
  EXPECT_FALSE(runtime_.WaitForLoad(kWait));
  EXPECT_STREQ(runtime_.load_error(), "model_not_found");

  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::LoadFailed);
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.5);
}

TEST_F(TinyRerankerRuntimeTest, DisabledSecureAndAbsentRuntimePreserveTheCandidates) {
  std::vector<core::Candidate> candidates{{"先", "さき", 0.5}, {"後", "あと", 1.0}};
  EXPECT_FALSE(runtime_.WaitForLoad(kWait));
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::LoadFailed);
  int loads = 0;
  runtime_.SetFactoryForTests([&loads](const auto&) {
    ++loads;
    return std::shared_ptr<ITinyRerankerRuntime>{};
  });
  EXPECT_EQ(runtime_.Apply(candidates, true), Outcome::SecureMode);
  EXPECT_EQ(loads, 0);
  EXPECT_FALSE(runtime_.WaitForLoad(kWait));
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::LoadFailed);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::LoadFailed);
  EXPECT_EQ(loads, 1);
  config_.enabled = false;
  runtime_.SetConfig(config_);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Disabled);
  EXPECT_EQ(loads, 1);
  EXPECT_EQ(candidates[0].surface, "先");
  EXPECT_DOUBLE_EQ(candidates[0].score, 0.5);
  EXPECT_EQ(candidates[1].surface, "後");
  EXPECT_DOUBLE_EQ(candidates[1].score, 1.0);
}

TEST_F(TinyRerankerRuntimeTest, ScoresOnlyTheTopThirtyWithStableTiesAndClampsTheAddition) {
  std::vector<core::Candidate> candidates;
  for (int index = 0; index < 30; ++index) {
    candidates.push_back({std::to_string(index), "", 1.0});
  }
  candidates.push_back({"新候補", "", 2.0});
  auto observed = std::make_shared<std::vector<std::array<float, 12>>>();
  Install([observed](auto rows, const auto&) {
    observed->assign(rows.begin(), rows.end());
    auto scores = std::vector<float>(rows.size(), 2.0f);
    scores.front() = -1.0f;
    return scores;
  });
  ASSERT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  ASSERT_EQ(observed->size(), 30u);
  EXPECT_EQ(observed->front()[6], 3.0f);
  EXPECT_EQ(candidates.front().surface, "新候補");
  EXPECT_DOUBLE_EQ(candidates.front().score, 2.0);
  for (int index = 0; index < 29; ++index) {
    const auto& candidate = candidates[static_cast<size_t>(index) + 1];
    EXPECT_EQ(candidate.surface, std::to_string(index));
    EXPECT_DOUBLE_EQ(candidate.score, 1.15);
  }
  EXPECT_EQ(candidates.back().surface, "29");
  EXPECT_DOUBLE_EQ(candidates.back().score, 1.0);
}

TEST_F(TinyRerankerRuntimeTest, PreparedBatchUsesAlignedSignalsAndIsTheForwardInput) {
  std::vector<core::Candidate> candidates;
  std::vector<UserSignals> user;
  for (int index = 0; index <= 30; ++index) {
    candidates.push_back({std::to_string(index), "", 1.0});
    user.push_back({static_cast<double>(index + 1), 0.25});
  }
  candidates.back().surface = "新候補";
  candidates.back().score = 2.0;
  candidates[4].rerank_signals.dictionary_score = std::numeric_limits<double>::quiet_NaN();
  ASSERT_TRUE(PrepareTinyRerankerBatch(candidates, std::span(user).first(1)).features.empty());

  const auto prepared = PrepareTinyRerankerBatch(candidates, user);
  ASSERT_EQ(prepared.indices.size(), 29u);
  ASSERT_EQ(prepared.features.size(), prepared.indices.size());
  EXPECT_EQ(prepared.indices.front(), 30u);
  EXPECT_EQ(prepared.indices.back(), 28u);  // An invalid row does not admit row 31.
  EXPECT_EQ(std::find(prepared.indices.begin(), prepared.indices.end(), 4u),
            prepared.indices.end());
  EXPECT_EQ(prepared.features.front()[6], 3.0f);
  for (size_t row = 0; row < prepared.features.size(); ++row) {
    EXPECT_EQ(prepared.features[row][2], static_cast<float>(prepared.indices[row] + 1));
    EXPECT_EQ(prepared.features[row][3], 0.25f);
  }

  auto observed = std::make_shared<std::vector<std::array<float, 12>>>();
  Install([observed](auto rows, const auto&) {
    observed->assign(rows.begin(), rows.end());
    return std::vector<float>(rows.size(), 0.0f);
  });
  ASSERT_EQ(runtime_.Apply(candidates, false, nullptr, {}, &prepared), Outcome::Applied);
  EXPECT_EQ(*observed, prepared.features);
}

TEST_F(TinyRerankerRuntimeTest, PredictionBatchesUseTheirOwnUserSignals) {
  std::vector<core::Candidate> dictionary{{"辞書", "じしょ", 1.0}};
  std::vector<core::Candidate> predictions{{"予測", "よそく", 1.0}};
  const std::array dictionary_user{UserSignals{2.0, 0.25}};
  const std::array prediction_user{UserSignals{3.0, 0.5}};
  auto observed = std::make_shared<std::vector<std::array<float, 12>>>();
  Install([observed](auto rows, const auto&) {
    observed->insert(observed->end(), rows.begin(), rows.end());
    return std::vector<float>(rows.size(), 0.0f);
  });
  ASSERT_EQ(runtime_.ApplyPredictionBatches(dictionary, predictions, false, nullptr,
                                            dictionary_user, prediction_user),
            Outcome::Applied);
  dictionary.clear();
  ASSERT_EQ(
      runtime_.ApplyPredictionBatches(dictionary, predictions, false, nullptr, {}, prediction_user),
      Outcome::Applied);
  ASSERT_EQ(observed->size(), 3u);
  EXPECT_EQ((*observed)[0][2], 2.0f);
  EXPECT_EQ((*observed)[0][3], 0.25f);
  EXPECT_EQ((*observed)[1][2], 3.0f);
  EXPECT_EQ((*observed)[1][3], 0.5f);
  EXPECT_EQ((*observed)[2], (*observed)[1]);
}

TEST_F(TinyRerankerRuntimeTest, InvalidFeaturesSkipOnlyTheirRowsAndDoNotTripTheBreaker) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  std::vector<core::Candidate> candidates{{"欠損", "", 0.7}, {"有効", "", 0.6}};
  auto observed_count = std::make_shared<std::atomic<size_t>>(0);
  Install([observed_count](auto rows, const auto&) {
    *observed_count = rows.size();
    return std::vector<float>(rows.size(), 1.0f);
  });
  candidates[0].rerank_signals.dictionary_score = std::numeric_limits<double>::infinity();
  candidates[1].rerank_signals.dictionary_score = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::InvalidInput);
  EXPECT_EQ(observed_count->load(), 0u);
  candidates[1].rerank_signals.dictionary_score.reset();
  ASSERT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  EXPECT_EQ(observed_count->load(), 1u);
  EXPECT_EQ(candidates[0].surface, "有効");
  EXPECT_DOUBLE_EQ(candidates[0].score, 0.75);
  EXPECT_DOUBLE_EQ(candidates[1].score, 0.7);
}

TEST_F(TinyRerankerRuntimeTest, MalformedOutputsAreAtomicAndSuccessAndReloadResetTheBreaker) {
  std::vector<core::Candidate> candidates{{"先", "", 0.5}, {"後", "", 1.0}};
  auto calls = std::make_shared<std::atomic<int>>(0);
  Install([calls](auto rows, const auto&) -> std::vector<float> {
    switch ((*calls)++) {
      case 1:
        return std::vector<float>(rows.size(), 0.0f);
      case 2:
        return {1.0f};
      case 3:
        return {1.0f, std::numeric_limits<float>::quiet_NaN()};
      default:
        throw std::runtime_error("mock failure");
    }
  });
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::InferError);
  EXPECT_EQ(candidates[0].surface, "先");
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  for (int failure = 0; failure < 3; ++failure) {
    EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::InferError);
    EXPECT_EQ(candidates[0].surface, "後");
    EXPECT_DOUBLE_EQ(candidates[0].score, 1.0);
    EXPECT_DOUBLE_EQ(candidates[1].score, 0.5);
  }
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::CircuitOpen);
  EXPECT_EQ(calls->load(), 5);
  Install([](auto rows, const auto&) { return std::vector<float>(rows.size(), 1.0f); });
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  EXPECT_DOUBLE_EQ(candidates[0].score, 1.15);
}

TEST_F(TinyRerankerRuntimeTest, WatchdogDiscardsTheLateResultAndOpensTheBreaker) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  auto stopped = std::make_shared<std::promise<void>>();
  auto completion = stopped->get_future();
  Install(
      [stopped](auto rows, const auto& stop) {
        WaitForStop(stop);
        stopped->set_value();
        return std::vector<float>(rows.size(), 1.0f);
      },
      10ms);

  std::vector<core::Candidate> candidates{{"先", "", 0.5}, {"後", "", 1.0}};
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Timeout);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::CircuitOpen);
  EXPECT_EQ(completion.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(candidates[0].surface, "先");
  EXPECT_DOUBLE_EQ(candidates[0].score, 0.5);
  EXPECT_DOUBLE_EQ(candidates[1].score, 1.0);
}

TEST_F(TinyRerankerRuntimeTest, ChangedConfigClosesAnOpenBreaker) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  auto calls = std::make_shared<std::atomic<int>>(0);
  Install([calls](auto rows, const auto&) {
    if ((*calls)++ == 0) throw std::runtime_error("mock failure");
    return std::vector<float>(rows.size(), 1.0f);
  });

  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::InferError);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::CircuitOpen);
  runtime_.SetConfig(config_);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::CircuitOpen);
  config_.timeout_ms = kTinyTimeoutMaxMs;
  runtime_.SetConfig(config_);
  ASSERT_TRUE(runtime_.WaitForLoad(kWait));
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  EXPECT_EQ(calls->load(), 2);
}

TEST_F(TinyRerankerRuntimeTest, ShortRequestBudgetSkipsWithoutStartingForward) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  const auto now = std::chrono::steady_clock::now();
  runtime_.SetClockForTests([now] { return now; });
  auto calls = std::make_shared<std::atomic<int>>(0);
  Install([calls](auto rows, const auto&) {
    ++*calls;
    return std::vector<float>(rows.size(), 1.0f);
  });

  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false, nullptr, now + 20ms), Outcome::Skipped);
  EXPECT_EQ(calls->load(), 0);
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.5);
  runtime_.SetClockForTests({});
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
}

TEST_F(TinyRerankerRuntimeTest, RequestDeadlineStopsForwardAndPendingWorkDoesNotCount) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  auto started = std::make_shared<std::promise<void>>();
  auto entered = started->get_future();
  auto stopped = std::make_shared<std::promise<void>>();
  auto saw_stop = stopped->get_future();
  std::promise<void> release;
  auto gate = release.get_future().share();
  auto mock = std::make_shared<MockTinyRerankerRuntime>(
      [started, stopped, gate](auto rows, const auto& stop) {
        started->set_value();
        WaitForStop(stop);
        stopped->set_value();
        gate.wait();
        return std::vector<float>(rows.size(), 1.0f);
      });
  // Only the injected clock is before this deadline, so the real future wait
  // cannot block while waiting for the worker to advance the simulated time.
  const auto deadline = std::chrono::steady_clock::now();
  runtime_.SetFactoryForTests([mock](const auto&) { return mock; }, 2s);
  ASSERT_TRUE(runtime_.WaitForLoad(kWait));
  // Preparing the batch uses most of the request budget: only the first reading is early.
  runtime_.SetClockForTests([deadline, &entered, first = true]() mutable {
    if (std::exchange(first, false)) return deadline - 3s;
    return entered.wait_for(0ms) == std::future_status::ready ? deadline : deadline - 1ms;
  });

  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false, nullptr, deadline), Outcome::Skipped);
  EXPECT_EQ(saw_stop.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.5);
  release.set_value();
}

TEST_F(TinyRerankerRuntimeTest, PendingTinyTimeoutCountsOncePerRequest) {
  config_.failure_threshold = 2;
  runtime_.SetConfig(config_);
  std::promise<void> release;
  auto gate = release.get_future().share();
  Install(
      [gate](auto rows, const auto&) {
        gate.wait();
        return std::vector<float>(rows.size(), 1.0f);
      },
      10ms);

  std::vector<core::Candidate> dictionary{{"辞書", "", 0.5}};
  std::vector<core::Candidate> predictions{{"予測", "", 0.7}};
  EXPECT_EQ(runtime_.ApplyPredictionBatches(dictionary, predictions, false, nullptr),
            Outcome::Timeout);
  EXPECT_EQ(runtime_.Apply(predictions, false), Outcome::Timeout);
  EXPECT_EQ(runtime_.Apply(predictions, false), Outcome::CircuitOpen);
  EXPECT_DOUBLE_EQ(dictionary.front().score, 0.5);
  EXPECT_DOUBLE_EQ(predictions.front().score, 0.7);
  release.set_value();
}

TEST_F(TinyRerankerRuntimeTest, PendingCanceledForwardCountsOnceItReachesTinyTimeout) {
  config_.failure_threshold = 2;
  runtime_.SetConfig(config_);
  constexpr auto timeout = 2s;
  const auto start = std::chrono::steady_clock::now();
  auto now = start;
  runtime_.SetClockForTests([&now] { return now; });
  auto canceled = std::make_shared<std::atomic<bool>>(false);
  auto stopped = std::make_shared<std::promise<void>>();
  auto saw_stop = stopped->get_future();
  std::promise<void> release;
  auto gate = release.get_future().share();
  Install(
      [canceled, stopped, gate](auto rows, const auto& stop) {
        canceled->store(true, std::memory_order_relaxed);
        WaitForStop(stop);
        stopped->set_value();
        gate.wait();
        return std::vector<float>(rows.size(), 1.0f);
      },
      timeout);

  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false, canceled.get()), Outcome::Skipped);
  EXPECT_EQ(saw_stop.wait_for(2s), std::future_status::ready);
  now = start + timeout - 1ms;
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  now = start + timeout;
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Timeout);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Timeout);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::CircuitOpen);
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.5);
  release.set_value();
}

// Reports the end of the thread that set it, after the thread released what it owned.
struct ThreadExitSignal {
  std::shared_ptr<std::promise<void>> ended;
  ~ThreadExitSignal() {
    if (ended) ended->set_value();
  }
};

void SignalWhenThisThreadEnds(std::shared_ptr<std::promise<void>> ended) {
  thread_local ThreadExitSignal signal;
  signal.ended = std::move(ended);
}

std::shared_ptr<ITinyRerankerRuntime> ConstantScore(float score) {
  return std::make_shared<MockTinyRerankerRuntime>(
      [score](auto rows, const auto&) { return std::vector<float>(rows.size(), score); });
}

TEST_F(TinyRerankerRuntimeTest, RequestsSkipDuringTheLoadWithoutCountingAsFailures) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  std::promise<void> release;
  auto gate = release.get_future().share();
  auto loads = std::make_shared<std::atomic<int>>(0);
  runtime_.SetFactoryForTests(
      [gate, loads](const auto&) {
        ++*loads;
        gate.wait();
        return ConstantScore(1.0f);
      },
      2s);
  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  // A request without time for a forward still starts the load.
  EXPECT_EQ(runtime_.Apply(candidates, false, nullptr, std::chrono::steady_clock::now()),
            Outcome::Skipped);
  for (int request = 0; request < 3; ++request) {
    EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  }
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.5);
  release.set_value();
  ASSERT_TRUE(runtime_.WaitForLoad(kWait));
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.65);
  EXPECT_EQ(loads->load(), 1);
}

TEST_F(TinyRerankerRuntimeTest, ChangesDuringTheLoadDiscardItsResultAndLoadOneAtATime) {
  const auto replacement = temp_ / "replacement.onnx";
  std::ofstream(replacement).put('x');
  struct Shared {
    std::mutex mutex;
    std::vector<std::filesystem::path> paths;
    std::weak_ptr<ITinyRerankerRuntime> first;
  };
  auto shared = std::make_shared<Shared>();
  std::promise<void> release;
  auto gate = release.get_future().share();
  runtime_.SetFactoryForTests(
      [shared, gate](const std::filesystem::path& path) {
        bool is_first = false;
        {
          std::lock_guard<std::mutex> lock(shared->mutex);
          is_first = shared->paths.empty();
          shared->paths.push_back(path);
        }
        if (!is_first) return ConstantScore(1.0f);
        gate.wait();
        auto runtime = ConstantScore(0.0f);
        shared->first = runtime;
        return runtime;
      },
      2s);
  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  config_.enabled = false;
  runtime_.SetConfig(config_);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Disabled);
  config_.enabled = true;
  config_.model_path = core::PathToUtf8(replacement);
  runtime_.SetConfig(config_);
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Skipped);
  release.set_value();
  ASSERT_TRUE(runtime_.WaitForLoad(kWait));
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Applied);
  EXPECT_DOUBLE_EQ(candidates.front().score, 0.65);  // The replacement's score, not the first's.
  std::lock_guard<std::mutex> lock(shared->mutex);
  EXPECT_EQ(shared->paths, (std::vector<std::filesystem::path>{model_, replacement}));
  EXPECT_TRUE(shared->first.expired());
}

TEST_F(TinyRerankerRuntimeTest, LoadFailuresNameTheirCauseAndNeverOpenTheBreaker) {
  config_.failure_threshold = 1;
  runtime_.SetConfig(config_);
  struct Case {
    const char* error;
    TinyRerankerRuntime::Factory factory;
  };
  const Case cases[]{
      {"schema_mismatch",
       [](const auto&) -> std::shared_ptr<ITinyRerankerRuntime> {
         throw TinyRerankerError("schema_mismatch");
       }},
      {"unexpected_exception",
       [](const auto&) -> std::shared_ptr<ITinyRerankerRuntime> {
         throw std::runtime_error("mock failure");
       }},
      {"runtime_unavailable", [](const auto&) { return std::shared_ptr<ITinyRerankerRuntime>{}; }},
      {"runtime_unavailable", {}},
  };
  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  for (const auto& load : cases) {
    SCOPED_TRACE(load.error);
    runtime_.SetFactoryForTests(load.factory);
    EXPECT_EQ(runtime_.load_error(), nullptr);
    EXPECT_FALSE(runtime_.WaitForLoad(kWait));
    EXPECT_STREQ(runtime_.load_error(), load.error);
    EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::LoadFailed);
    EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::LoadFailed);
  }
}

TEST_F(TinyRerankerRuntimeTest, TimeoutCancelsARuntimeThatDoesNotPollTheStopFlag) {
  class CancelableRuntime final : public ITinyRerankerRuntime {
   public:
    std::vector<float> Infer(std::span<const std::array<float, 12>> rows,
                             const std::atomic<bool>& stop) override {
      const bool woke = canceled_.get_future().wait_for(kWait) == std::future_status::ready;
      finished.set_value(woke && stop.load(std::memory_order_relaxed));
      return std::vector<float>(rows.size(), 1.0f);
    }
    void Cancel() noexcept override { canceled_.set_value(); }
    std::promise<bool> finished;

   private:
    std::promise<void> canceled_;
  };
  auto runtime = std::make_shared<CancelableRuntime>();
  auto finished = runtime->finished.get_future();
  runtime_.SetFactoryForTests([runtime](const auto&) { return runtime; }, 10ms);
  ASSERT_TRUE(runtime_.WaitForLoad(kWait));
  std::vector<core::Candidate> candidates{{"先", "", 0.5}};
  EXPECT_EQ(runtime_.Apply(candidates, false), Outcome::Timeout);
  EXPECT_TRUE(finished.get());
}

TEST_F(TinyRerankerRuntimeTest, DestructionKeepsTheSessionOfAForwardThatIgnoresTheStop) {
  std::promise<void> release;
  auto gate = release.get_future().share();
  auto ended = std::make_shared<std::promise<void>>();
  auto worker_ended = ended->get_future();
  auto session = std::make_shared<std::weak_ptr<ITinyRerankerRuntime>>();
  {
    TinyRerankerRuntime owner;
    owner.SetConfig(config_);
    owner.SetFactoryForTests(
        [gate, ended, session](const auto&) {
          auto runtime =
              std::make_shared<MockTinyRerankerRuntime>([gate, ended](auto rows, const auto&) {
                SignalWhenThisThreadEnds(ended);
                gate.wait();
                return std::vector<float>(rows.size(), 1.0f);
              });
          *session = runtime;
          return runtime;
        },
        10ms);
    ASSERT_TRUE(owner.WaitForLoad(kWait));
    std::vector<core::Candidate> candidates{{"先", "", 0.5}};
    ASSERT_EQ(owner.Apply(candidates, false), Outcome::Timeout);
  }
  release.set_value();
  ASSERT_EQ(worker_ended.wait_for(kWait), std::future_status::ready);
  EXPECT_FALSE(session->expired());
}

TEST_F(TinyRerankerRuntimeTest, DestructionKeepsTheSessionOfALoadThatFinishesLater) {
  std::promise<void> release;
  auto gate = release.get_future().share();
  auto ended = std::make_shared<std::promise<void>>();
  auto worker_ended = ended->get_future();
  auto session = std::make_shared<std::weak_ptr<ITinyRerankerRuntime>>();
  {
    TinyRerankerRuntime owner;
    owner.SetConfig(config_);
    owner.SetFactoryForTests([gate, ended, session](const auto&) {
      SignalWhenThisThreadEnds(ended);
      gate.wait();
      auto runtime = ConstantScore(1.0f);
      *session = runtime;
      return runtime;
    });
    EXPECT_FALSE(owner.WaitForLoad(0ms));
  }
  release.set_value();
  ASSERT_EQ(worker_ended.wait_for(kWait), std::future_status::ready);
  EXPECT_FALSE(session->expired());
}

}  // namespace
}  // namespace azookey::reranker
