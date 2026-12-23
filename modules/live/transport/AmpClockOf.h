#pragma once

#include "live/types/LiveClock.h"

#include "amp/L1/Clock.h"

#include <cstdint>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A `LiveClock` handed to the mesh or Amp where they take Amp's clock (calls-through-live CT002): live's one adapter,
 * so live's users name only `LiveClock`. It reads the clock it was given, which outlives it; any thread may read it.
 */
class AmpClockOf final : public pp::adp::Clock {
public:
  explicit AmpClockOf(const LiveClock& clock) : clock_(clock) {}
  int64_t NowMs() const override { return clock_.NowMs(); }

private:
  const LiveClock& clock_;
};

} // namespace pp::live
