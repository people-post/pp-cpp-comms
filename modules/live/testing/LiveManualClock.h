#pragma once

#include "live/types/LiveClock.h"

#include <atomic>
#include <cstdint>
#include "live/types/Names.h"

namespace pp::live::live_testing {

/**
 * A `LiveClock` a test moves by hand. Atomic: a test thread advances it while product threads (media capture, a
 * relay's I/O) read it.
 */
class LiveManualClock final : public LiveClock {
public:
  explicit LiveManualClock(const int64_t start_ms = 0) : now_ms_(start_ms) {}
  int64_t NowMs() const override { return now_ms_.load(std::memory_order_acquire); }
  void Advance(const int64_t delta_ms) { now_ms_.fetch_add(delta_ms, std::memory_order_acq_rel); }
  void Set(const int64_t now_ms) { now_ms_.store(now_ms, std::memory_order_release); }

private:
  std::atomic<int64_t> now_ms_{0};
};

} // namespace pp::live::live_testing
