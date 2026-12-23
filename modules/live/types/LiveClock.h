#pragma once

#include <cstdint>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A clock in live's words (calls-through-live CT002): milliseconds that only move forward, compared only with each
 * other (its epoch is arbitrary). Live's users time their waits on one and hand it to live; live adapts it where the
 * mesh takes Amp's clock (`AmpClockOf`), so no user names Amp's. Any thread may read one.
 */
class LiveClock {
public:
  virtual ~LiveClock() = default;
  virtual int64_t NowMs() const = 0;
};

/**
 * The process's clock that goes on counting while the device sleeps (`util::MonotonicNowMs`), so a gap that spans a
 * suspend shows as one: the call paths' clock (liveness, the attach wait, the keys' windows). Stateless.
 */
const LiveClock& MonotonicNowLiveClock();

/**
 * The process's steady clock (std::chrono::steady_clock), which stops while Linux and Android are suspended: the short
 * waits that should not fire on wake. Stateless.
 */
const LiveClock& SteadyLiveClock();

} // namespace pp::live
