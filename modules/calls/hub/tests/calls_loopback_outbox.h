#pragma once

#include "live/testing/LoopbackOutbox.h"
#include "calls/types/Names.h"

namespace pp::calls {

/** Calls' tests' name for live's test loopback (renamed with the rest in S5, LS003). */
template <typename Event>
using CallsLoopbackOutbox = LoopbackOutbox<Event>;

} // namespace pp::calls
