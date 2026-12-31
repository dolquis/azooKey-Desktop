#pragma once

#include <chrono>
#include <functional>
#include <thread>

namespace azookey::learning {

// Default bound for retrying transient Windows sharing and lock violations
// while opening, flushing, or replacing a persisted file. Callers that hold a
// lock other requests wait on pass zero to try once and keep their data dirty.
inline constexpr std::chrono::milliseconds kTransientFileRetryBudget{500};

// The time a Host start may spend waiting out transient Windows conflicts
// while it reads its stores. One instance is shared by every store the start
// loads, so files that stay held delay the start once, not once per store. The
// typo load that a pipe Host puts off until it listens has its own.
// Only a start passes one: a load that runs under a lock tries each read once.
// Tests replace now and sleep.
struct TransientReadRetry {
  std::chrono::milliseconds remaining{kTransientFileRetryBudget};
  std::function<std::chrono::steady_clock::time_point()> now = [] {
    return std::chrono::steady_clock::now();
  };
  std::function<void(std::chrono::steady_clock::duration)> sleep =
      [](std::chrono::steady_clock::duration duration) { std::this_thread::sleep_for(duration); };
};

}  // namespace azookey::learning
