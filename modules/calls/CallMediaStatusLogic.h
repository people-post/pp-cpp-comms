#pragma once

#include "live/LiveSessionPath.h"
#include "calls/types/CallLifecycleTypes.h"

#include <optional>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * The call's media Status is a projection (LS009 5c, change 9): of the path its join picked and its session's path as
 * the paths last reported it. Nothing writes it. LiveCalls applies these.
 */
struct CallMediaFacts {
  /** The path the join picked (the joined count; the relay keeps it once it has the call). */
  CallMediaPath pick = CallMediaPath::Undecided;
  /** The session's path. */
  LiveSessionPath path;
  /** The call's media has been live (a call that was live never reads Connecting again: k4). */
  bool was_live = false;
};

/**
 * What a connecting call is doing on the relay's side, for the screen's words: the path's take, or, for a call the
 * relay has picked with no take yet, waiting for the owner's relay.
 */
inline LiveSessionPath::Take CallMediaTakeOf(const CallMediaFacts& f) {
  if (f.path.take != LiveSessionPath::Take::None) {
    return f.path.take;
  }
  if (f.pick == CallMediaPath::Hop && !f.path.Runs()) {
    return LiveSessionPath::Take::Waiting;
  }
  return LiveSessionPath::Take::None;
}

/** What the call's media shows: None until a path is picked or runs, then Connecting, Live or Reconnecting. */
inline CallMediaStatus CallMediaStatusOf(const CallMediaFacts& f) {
  if (f.path.Is(LiveSessionPath::State::Live) && f.path.take == LiveSessionPath::Take::None) {
    return CallMediaStatus::Live;
  }
  if (f.path.Is(LiveSessionPath::State::Recovering)) {
    return CallMediaStatus::Reconnecting; // a lost link, never heard, a lost seat or the relay's cut-off
  }
  if (f.path.Runs() || f.path.take != LiveSessionPath::Take::None || f.pick != CallMediaPath::Undecided) {
    // A call that was live and is not moving onto the relay is getting its media back (an escalation's restart, a
    // lost path): Reconnecting, the timer running on.
    return f.was_live && CallMediaTakeOf(f) == LiveSessionPath::Take::None ? CallMediaStatus::Reconnecting
                                                                           : CallMediaStatus::Connecting;
  }
  return CallMediaStatus::None; // a ring, or a call deciding its path: nothing to show yet
}

/**
 * The 1:1 planner asks to arm while the Status does not allow the direct path yet: honoured only in
 * the phases where a call is being set up (accept / joined / media connecting).
 */
inline bool ShouldHonorDirectArmingRequest(const CallPhase phase) {
  return phase == CallPhase::Accepting || phase == CallPhase::JoinedLocal || phase == CallPhase::MediaConnecting;
}

} // namespace pp::calls
