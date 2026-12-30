#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "TestByteCrypto.h"

namespace azookey::learning::test {

// The test cipher, which can hold or fail the save of the one store that was given it.
class HeldSaveCrypto final : public ByteCrypto {
 public:
  enum class End { Succeeds, Fails, Throws };

  ~HeldSaveCrypto() override { Release(); }

  // Holds the next save before it writes, until Release, and then ends it so.
  void HoldNext(End end = End::Succeeds) {
    std::lock_guard lock(mutex_);
    hold_next_ = true;
    held_ = released_ = false;
    held_end_ = end;
  }
  // How every save that is not held ends from now on.
  void EndOthers(End end) {
    std::lock_guard lock(mutex_);
    end_ = end;
  }
  bool WaitUntilHeld() const {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(10), [&] { return held_; });
  }
  void Release() const {
    std::lock_guard lock(mutex_);
    released_ = true;
    cv_.notify_all();
  }
  size_t saves() const {
    std::lock_guard lock(mutex_);
    return saves_;
  }

  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    auto end = End::Succeeds;
    {
      std::unique_lock lock(mutex_);
      ++saves_;
      end = end_;
      if (hold_next_) {
        hold_next_ = false;
        end = held_end_;
        held_ = true;
        cv_.notify_all();
        cv_.wait(lock, [&] { return released_; });
      }
    }
    if (end == End::Throws) throw std::runtime_error("synthetic save failure");
    return end == End::Succeeds && crypto_.Encrypt(plain, cipher);
  }
  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    return crypto_.Decrypt(cipher, plain);
  }

 private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  mutable bool hold_next_{false};
  mutable bool held_{false};
  mutable bool released_{false};
  mutable size_t saves_{0};
  End held_end_{End::Succeeds};
  End end_{End::Succeeds};
  TestByteCrypto crypto_;
};

// Ends the hold when a test leaves early, before the futures declared above it wait.
struct ReleaseOnExit {
  const HeldSaveCrypto& crypto;
  ~ReleaseOnExit() { crypto.Release(); }
};

}  // namespace azookey::learning::test
