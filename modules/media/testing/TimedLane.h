#pragma once
// A queue of an emulated phone (audio-resilience B4): the tests' stand-in for a main thread, a dispatch queue or a
// host's looper.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace pp::media::media_testing {

/**
 * A thread running what is posted to it in due-time order (posting order among equals), one at a time. Stop drops
 * what is pending, waits for what runs and drops every later post.
 */
class TimedLane {
  using Clock = std::chrono::steady_clock;

public:
  TimedLane() : thread_([this] { Run(); }) {}
  ~TimedLane() { Stop(); }
  TimedLane(const TimedLane&) = delete;
  TimedLane& operator=(const TimedLane&) = delete;

  void Post(const std::chrono::milliseconds delay, std::function<void()> fn) {
    {
      std::lock_guard lock(mu_);
      if (stopping_) {
        return;
      }
      queue_.emplace(std::make_pair(Clock::now() + delay, next_++), std::move(fn));
    }
    cv_.notify_all();
  }

  void Stop() {
    {
      std::lock_guard lock(mu_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
      queue_.clear();
    }
    cv_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  /** Nothing due within `horizon` is pending, and nothing runs. */
  bool Idle(const std::chrono::milliseconds horizon) const {
    std::lock_guard lock(mu_);
    return !running_ && (queue_.empty() || queue_.begin()->first.first > Clock::now() + horizon);
  }

private:
  void Run() {
    std::unique_lock lock(mu_);
    for (;;) {
      if (stopping_) {
        return;
      }
      if (queue_.empty()) {
        cv_.wait(lock);
        continue;
      }
      const auto due = queue_.begin()->first.first;
      if (due > Clock::now()) {
        cv_.wait_until(lock, due);
        continue;
      }
      std::function<void()> fn = std::move(queue_.begin()->second);
      queue_.erase(queue_.begin());
      running_ = true;
      lock.unlock();
      fn();
      lock.lock();
      running_ = false;
    }
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::map<std::pair<Clock::time_point, uint64_t>, std::function<void()>> queue_;
  uint64_t next_ = 0;
  bool stopping_ = false;
  bool running_ = false;
  std::thread thread_;
};

} // namespace pp::media::media_testing
