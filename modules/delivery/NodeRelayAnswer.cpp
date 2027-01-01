#include "delivery/NodeRelayAnswer.h"

#include <utility>

namespace pp::delivery {

void NodeRelayAnswer::Ask() {
  std::lock_guard lock(mutex_);
  asked_ = true;
}

bool NodeRelayAnswer::Asked() const {
  std::lock_guard lock(mutex_);
  return asked_;
}

bool NodeRelayAnswer::Taken() const {
  std::lock_guard lock(mutex_);
  return taken_.value_or(false);
}

void NodeRelayAnswer::End(const bool taken) {
  std::function<void(bool)> done;
  {
    std::lock_guard lock(mutex_);
    if (taken_) {
      return;
    }
    taken_ = taken;
    done = std::exchange(done_, nullptr);
  }
  if (done) {
    done(taken);
  }
}

void NodeRelayAnswer::WhenEnded(std::function<void(bool taken)> done) {
  bool taken = false;
  {
    std::lock_guard lock(mutex_);
    if (!taken_) {
      done_ = std::move(done);
      return;
    }
    taken = *taken_;
  }
  done(taken);
}

} // namespace pp::delivery
