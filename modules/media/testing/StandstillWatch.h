#pragma once
// Tells a machine that stood still from sound that was lost. The audio rigs run in real time, so to their meters the
// two look the same.

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace pp::media::media_testing {

/**
 * A thread of its own that naps 20 ms at a time: a nap that ends 200 ms late or more is the machine's doing, never the
 * product's (a fault that stalls the audio threads does not make this one late; it shares no lock with them).
 * Thread-safe.
 */
class StandstillWatch {
public:
  using Clock = std::chrono::steady_clock;

  /** The process's one, watching from the first call on: a rig calls it as it starts. */
  static StandstillWatch& Get();

  /** The machine stood still at some time from `since` on, or does so up to now. */
  bool StoodStillSince(Clock::time_point since) const;
  /** How long it stood still in all since the watch began: the difference of two reads is what lay between them. */
  std::chrono::milliseconds Total() const;

  StandstillWatch(const StandstillWatch&) = delete;
  StandstillWatch& operator=(const StandstillWatch&) = delete;

private:
  StandstillWatch();
  ~StandstillWatch();
  void Run();
  /** The late nap that runs now, or zero. Under mu_. */
  Clock::duration NowLate() const;

  std::atomic<bool> stop_{false};
  mutable std::mutex mu_;
  Clock::time_point last_nap_ = Clock::now(); // when the last nap ended
  Clock::time_point last_standstill_{};       // when the last late one did (none yet: the epoch)
  Clock::duration total_{};
  std::thread thread_; // last: it uses the rest
};

} // namespace pp::media::media_testing
