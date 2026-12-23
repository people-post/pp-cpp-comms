#include "live/types/LiveClock.h"

#include "common/Utilities.h"

#include <chrono>

namespace pp::live {

namespace {

class MonotonicNow final : public LiveClock {
public:
  int64_t NowMs() const override { return ::pp::util::MonotonicNowMs(); }
};

class Steady final : public LiveClock {
public:
  int64_t NowMs() const override {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }
};

} // namespace

const LiveClock& MonotonicNowLiveClock() {
  static const MonotonicNow clock;
  return clock;
}

const LiveClock& SteadyLiveClock() {
  static const Steady clock;
  return clock;
}

} // namespace pp::live
