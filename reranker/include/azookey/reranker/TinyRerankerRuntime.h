#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "azookey/core/Candidate.h"
#include "azookey/reranker/FeatureExtractor.h"

namespace azookey::reranker {

inline constexpr int kTinyTimeoutMinMs = 10;
inline constexpr int kTinyTimeoutMaxMs = 20;
inline constexpr int kTinyFailureMin = 1;
inline constexpr int kTinyFailureMax = 10;

struct TinyRerankerConfig {
  bool enabled{};
  std::string model_path;
  int timeout_ms{15};
  int failure_threshold{3};
  bool operator==(const TinyRerankerConfig&) const = default;
};

TinyRerankerConfig ClampTinyRerankerConfig(TinyRerankerConfig config);

std::optional<std::filesystem::path> ResolveTinyRerankerModelPath(
    const std::string& explicit_path, const std::filesystem::path& user_models,
    const std::filesystem::path& bundled_models);

struct TinyRerankerBatch {
  std::vector<size_t> indices;
  std::vector<std::array<float, 12>> features;
};

// Indices refer to the original candidate order. An empty user span supplies
// default signals. A nonempty span must have one entry per candidate.
TinyRerankerBatch PrepareTinyRerankerBatch(const std::vector<core::Candidate>& candidates,
                                           std::span<const UserSignals> user = {});

class ITinyRerankerRuntime {
 public:
  virtual ~ITinyRerankerRuntime() = default;
  // One [N,12] batch, one score for each row of [N,1]. The watchdog sets stop on timeout
  // or cancellation. Inputs and the runtime remain alive for the duration of Infer.
  virtual std::vector<float> Infer(std::span<const std::array<float, 12>> features,
                                   const std::atomic<bool>& stop) = 0;
  // Called on the watchdog's thread after it sets stop, possibly while Infer runs and possibly
  // after Infer returned. A runtime that cannot poll stop interrupts its forward here.
  virtual void Cancel() noexcept {}
};

// Names why a model could not be loaded or a forward failed. The code is a fixed word that can go
// to the structured log; it never holds a path or an OS message.
class TinyRerankerError : public std::runtime_error {
 public:
  explicit TinyRerankerError(const char* code) : std::runtime_error(code), code_(code) {}
  const char* code() const noexcept { return code_; }

 private:
  const char* code_;
};

enum class TinyRerankOutcome {
  Applied,
  Disabled,
  SecureMode,
  LoadFailed,
  InvalidInput,
  Timeout,
  InferError,
  CircuitOpen,
  Skipped,
};

const char* TinyRerankReason(TinyRerankOutcome outcome);

// The caller serializes configuration and inference. At most one forward remains in flight,
// including across session resets. A late forward owns only its runtime, batch, and stop flag.
// The first eligible request starts loading the model on a background thread, and requests are
// skipped until the load finishes. At most one load runs at a time: a reset during a load discards
// its result and starts the next load afterwards.
class TinyRerankerRuntime {
 public:
  // Runs on the loading thread.
  using Factory =
      std::function<std::shared_ptr<ITinyRerankerRuntime>(const std::filesystem::path&)>;
  using Deadline = std::optional<std::chrono::steady_clock::time_point>;

  TinyRerankerRuntime();
  // Waits a bounded time for the load and the forward in flight. Whatever is still running then
  // keeps its session until the process ends, because freeing a session that runs would crash.
  ~TinyRerankerRuntime();
  TinyRerankerRuntime(const TinyRerankerRuntime&) = delete;
  TinyRerankerRuntime& operator=(const TinyRerankerRuntime&) = delete;

  void SetConfig(TinyRerankerConfig config);
  void SetModelDirectories(std::filesystem::path user_models, std::filesystem::path bundled_models);
  void SetFactoryForTests(Factory factory, std::optional<std::chrono::milliseconds> timeout = {});
  void SetClockForTests(std::function<std::chrono::steady_clock::time_point()> now);
  // A prepared batch must describe this candidate list before any score or order changes.
  TinyRerankOutcome Apply(std::vector<core::Candidate>& candidates, bool secure,
                          const std::atomic<bool>* cancel = nullptr, Deadline deadline = {},
                          const TinyRerankerBatch* prepared = nullptr);
  TinyRerankOutcome ApplyPredictionBatches(std::vector<core::Candidate>& dictionary,
                                           std::vector<core::Candidate>& predictions, bool secure,
                                           const std::atomic<bool>* cancel,
                                           std::span<const UserSignals> dictionary_user = {},
                                           std::span<const UserSignals> prediction_user = {});
  // Starts the load if the current settings need one and waits for it. Returns whether a model is
  // ready. Tests and benchmarks call this before they expect the first forward.
  bool WaitForLoad(std::chrono::milliseconds timeout);
  // The fixed word for the last load failure, or nullptr.
  const char* load_error() const { return load_error_; }

 private:
  struct LoadResult {
    std::shared_ptr<ITinyRerankerRuntime> runtime;
    const char* error{};
  };
  static LoadResult Load(const Factory& factory, const std::string& model_path,
                         const std::filesystem::path& user_models,
                         const std::filesystem::path& bundled_models);
  // Returns whether the load for the current settings has finished, waiting up to timeout.
  bool PollLoad(std::chrono::milliseconds timeout);
  // Apply one forward without treating its success as a request-level success.
  TinyRerankOutcome ApplyBatch(std::vector<core::Candidate>& candidates, bool secure,
                               const std::atomic<bool>* cancel, Deadline deadline,
                               std::span<const UserSignals> user,
                               const TinyRerankerBatch* prepared = nullptr);
  void ResetSession();
  TinyRerankOutcome RecordFailure(TinyRerankOutcome outcome);

  TinyRerankerConfig config_;
  std::filesystem::path user_models_;
  std::filesystem::path bundled_models_;
  Factory factory_;
  std::optional<std::chrono::milliseconds> timeout_for_tests_;
  std::function<std::chrono::steady_clock::time_point()> now_for_tests_;
  std::shared_ptr<ITinyRerankerRuntime> runtime_;
  const char* load_error_{};
  std::future<LoadResult> loading_;
  bool loading_stale_{};
  bool load_finished_{};
  std::future<std::vector<float>> pending_;
  // The runtime of the forward in flight, which a reset may already have released here.
  std::weak_ptr<ITinyRerankerRuntime> pending_runtime_;
  std::chrono::steady_clock::time_point pending_started_{};
  bool pending_timed_out_{};
  int failures_{};
};

}  // namespace azookey::reranker
