#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace azookey::learning {

// The steps of one learning store save, in the order they run. A step that is
// not reached stays at zero.
enum class SaveStage : uint8_t {
  Prune,      // Dropping records over the limits, before LearningStore::Save.
  Copy,       // Copying the store, so that the rest runs without its owner's lock.
  Prepare,    // Checks before the text is built, with the copy kept aside of a file that had
              // rows Load could not parse.
  Serialize,  // Building the TSV text.
  LockWait,   // Waiting for the file lock.
  Verify,     // Reading and decrypting the stored file, so that it may be replaced.
  Encrypt,
  Write,    // Writing the temporary file.
  Flush,    // Flushing the temporary file to disk.
  Replace,  // Renaming it over the stored file.
  Cleanup,  // Removing the M7 file once the v2 file holds its rows.
  Count,
};

constexpr std::string_view SaveStageName(SaveStage stage) {
  constexpr std::array<std::string_view, static_cast<size_t>(SaveStage::Count)> names = {
      "prune",   "copy",  "prepare", "serialize", "lock_wait", "verify",
      "encrypt", "write", "flush",   "replace",   "cleanup"};
  return stage < SaveStage::Count ? names[static_cast<size_t>(stage)] : std::string_view();
}

// The save that is running now, for threads that must not wait for it: one thread at a time
// saves, any number read, and nobody takes a lock.
class SaveProgress {
 public:
  using Clock = std::chrono::steady_clock;
  struct Stall {
    SaveStage stage{SaveStage::Count};
    Clock::duration elapsed{};  // Since the running part of the save started.
  };

  // The stage that began last.
  SaveStage stage() const { return stage_.load(); }

  // The running save, or the part of it up to SaveStageTimings::End, once it has taken
  // `threshold`, to the first caller only.
  std::optional<Stall> TakeStall(Clock::duration threshold) {
    const auto started = started_.load();
    if (started == kIdle) return std::nullopt;
    const auto elapsed = Clock::now().time_since_epoch() - Clock::duration(started);
    if (elapsed < threshold) return std::nullopt;
    const auto stage = stage_.load();
    // The save may have ended, or another begun, since `started` was read.
    if (started_.load() != started) return std::nullopt;
    auto reported = reported_.load();
    if (reported >= started || !reported_.compare_exchange_strong(reported, started))
      return std::nullopt;
    return Stall{stage, elapsed};
  }

 private:
  friend class SaveStageTimings;
  static constexpr Clock::rep kIdle = 0;

  std::atomic<Clock::rep> started_{kIdle};
  std::atomic<Clock::rep> reported_{kIdle};  // started_ of the save TakeStall returned last.
  std::atomic<SaveStage> stage_{SaveStage::Count};
};

// Where one save spent its time. Holds no path and no content, so it may be
// logged as it is. Used by one thread, which `progress`, when given, lets others follow.
class SaveStageTimings {
 public:
  using Clock = std::chrono::steady_clock;

  explicit SaveStageTimings(SaveProgress* progress = nullptr) : progress_(progress) {}
  // Lets others follow the save from its next stage.
  void Follow(SaveProgress* progress) { progress_ = progress; }
  ~SaveStageTimings() { End(); }
  SaveStageTimings(const SaveStageTimings&) = delete;
  SaveStageTimings& operator=(const SaveStageTimings&) = delete;

  // Ends the running stage, if any, and starts `stage`. A stage that runs twice adds up.
  void Begin(SaveStage stage) {
    const auto now = Clock::now();
    Charge(now);
    current_ = stage;
    started_ = now;
    if (!progress_) return;
    progress_->stage_ = stage;
    if (progress_->started_ == SaveProgress::kIdle)
      progress_->started_ = now.time_since_epoch().count();
  }
  // Ends the save, or the part of it that runs before its thread lets go of a lock.
  void End() {
    if (current_ == SaveStage::Count) return;
    Charge(Clock::now());
    if (progress_) progress_->started_ = SaveProgress::kIdle;
  }

  Clock::duration elapsed(SaveStage stage) const { return elapsed_[static_cast<size_t>(stage)]; }
  Clock::duration total() const {
    Clock::duration sum{};
    for (const auto value : elapsed_) sum += value;
    return sum;
  }

 private:
  void Charge(Clock::time_point now) {
    if (current_ != SaveStage::Count) elapsed_[static_cast<size_t>(current_)] += now - started_;
    current_ = SaveStage::Count;
  }

  SaveProgress* progress_;
  std::array<Clock::duration, static_cast<size_t>(SaveStage::Count)> elapsed_{};
  SaveStage current_{SaveStage::Count};
  Clock::time_point started_{};
};

// Starts a stage for a caller that may not measure.
inline void BeginStage(SaveStageTimings* timings, SaveStage stage) {
  if (timings) timings->Begin(stage);
}

}  // namespace azookey::learning
