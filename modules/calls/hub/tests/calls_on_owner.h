#pragma once

#include "live/testing/OnOwner.h"

#include <utility>
#include "calls/types/Names.h"

namespace pp::calls {

/** Run `run` on the calls owner (the media sessions' owner) and return its result. */
template <typename F>
auto OnCallsOwner(F&& run) -> decltype(run()) {
  return OnMediaSessionsOwner(std::forward<F>(run));
}

} // namespace pp::calls
