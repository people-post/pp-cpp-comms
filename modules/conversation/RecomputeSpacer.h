#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * How soon a group's roster is recomputed after a change came. At once, as long as that is quick. When the last one took
 * long enough to notice (kNoticeableMs), the next starts no sooner than kRest times as long after it: the changes of a
 * burst queue as they come and go into one recompute, so however many come, the rules take about a tenth of a core.
 * Never later than kMostMs: a recompute can have looked long because the process stood still. Thread-safe.
 */
class RecomputeSpacer {
public:
  static constexpr int64_t kNoticeableMs = 5;
  static constexpr int64_t kRest = 10;
  static constexpr int64_t kMostMs = 3'000;

  explicit RecomputeSpacer(std::function<int64_t()> monotonic_ms) : now_(std::move(monotonic_ms)) {}

  int64_t Now() const { return now_(); }

  /** How long the group's next recompute has to wait; 0: not at all. */
  int64_t WaitMs(const std::string& group_id) const {
    std::lock_guard lock(mutex_);
    const auto next = next_.find(group_id);
    return next == next_.end() ? 0 : std::max<int64_t>(next->second - now_(), 0);
  }

  /** `recompute` as the group's one, timed. */
  template <typename F>
  auto Run(const std::string& group_id, F recompute) {
    const int64_t started = now_();
    auto result = recompute();
    const int64_t ended = now_();
    std::lock_guard lock(mutex_);
    if (ended - started >= kNoticeableMs) {
      next_[group_id] = ended + std::min(kRest * std::min(ended - started, kMostMs), kMostMs);
    } else {
      next_.erase(group_id);
    }
    return result;
  }

private:
  const std::function<int64_t()> now_;
  mutable std::mutex mutex_;
  std::map<std::string, int64_t> next_;
};

} // namespace pp::conversation
