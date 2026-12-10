#pragma once

#include "live/LiveSessionPath.h"

namespace pp::live::live_testing {

/** A session path on the pair, for tests that report a path. */
inline LiveSessionPath PairPathAt(const LiveSessionPath::State state,
                                  const LiveSessionPath::Why why = LiveSessionPath::Why::None) {
  LiveSessionPath path;
  path.state = state;
  path.why = why;
  path.transport = LivePathKind::Pair;
  return path;
}

/** A session path on the relay seat (with the take it is in), for tests that report a path. */
inline LiveSessionPath RelayPathAt(const LiveSessionPath::State state,
                                   const LiveSessionPath::Take take = LiveSessionPath::Take::None) {
  LiveSessionPath path;
  path.state = state;
  path.transport = LivePathKind::RelaySeat;
  path.take = take;
  return path;
}

} // namespace pp::live::live_testing
