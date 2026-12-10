#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <utility>

namespace pp::core::test {

/**
 * Drives `pump` (a hand-driven harness's turn: AmpMeshHarness::PumpBoth) on a thread of its own, about once a
 * millisecond, from construction to destruction: what a product's driver thread does while a worker blocks in a sync
 * call (a relay call, a history page). The caller must not pump the harness itself meanwhile (one driver at a time).
 */
class PumpInBackground {
public:
  explicit PumpInBackground(std::function<void()> pump)
      : thread_([this, pump = std::move(pump)]() {
          while (!stop_.load(std::memory_order_acquire)) {
            pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }) {}
  ~PumpInBackground() {
    stop_.store(true, std::memory_order_release);
    thread_.join();
  }
  PumpInBackground(const PumpInBackground&) = delete;
  PumpInBackground& operator=(const PumpInBackground&) = delete;

private:
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

} // namespace pp::core::test
