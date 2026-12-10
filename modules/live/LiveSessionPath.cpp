#include "live/LiveSessionPath.h"

#include "live/types/Names.h"

namespace pp::live {
namespace {

using State = LiveSessionPath::State;
using Why = LiveSessionPath::Why;

LivePathStep Ignore(const LiveSessionPath& now) {
  return LivePathStep{LivePathDecision::Ignore, now};
}

LivePathStep Keep(const LiveSessionPath& now) {
  return LivePathStep{LivePathDecision::Keep, now};
}

LivePathStep To(const LiveSessionPath& now, const State state, const Why why = Why::None) {
  LiveSessionPath next = now;
  next.state = state;
  next.why = why;
  return LivePathStep{LivePathDecision::Transition, next};
}

} // namespace

LivePathStep DecidePathStep(const LiveSessionPath& now, const LivePathEvent event, const LivePathFacts& facts) {
  if (facts.stopping && event != LivePathEvent::Stop && event != LivePathEvent::Release) {
    return Ignore(now);
  }
  switch (event) {
    case LivePathEvent::Connect: {
      if (!facts.allowed) {
        return Ignore(now);
      }
      if (facts.media_live &&
          (now.Is(State::Live) || now.Is(State::Connecting) || now.Recovering(Why::NeverHeard))) {
        return Keep(now); // already carrying (or connecting) this session's media
      }
      if (!facts.peer_known) {
        return Ignore(now);
      }
      LivePathStep step = To(now, State::Connecting);
      step.next.transport = LivePathKind::Pair;
      return step;
    }
    case LivePathEvent::Connected:
      if (now.Is(State::Idle)) {
        return Ignore(now); // a late success after a stop or a failure
      }
      if (!facts.allowed && !now.Is(State::Live)) {
        return Ignore(now);
      }
      return now.Is(State::Live) ? Keep(now) : To(now, State::Live);
    case LivePathEvent::Failed:
      return now.Is(State::Idle) ? Ignore(now) : To(now, State::Idle);
    case LivePathEvent::NeverHeard:
      return now.Is(State::Live) ? To(now, State::Recovering, Why::NeverHeard) : Ignore(now);
    case LivePathEvent::Escalated:
      return now.Is(State::Live) || now.Recovering(Why::NeverHeard) ? To(now, State::Connecting) : Ignore(now);
    case LivePathEvent::Migrated:
      // Only a session with media has a path to move. Live stays Live; a recovering one (TX-only escalated make-before-
      // break, or reconnected) carries again on its new link.
      if (now.Is(State::Live)) {
        return Keep(now);
      }
      return now.Is(State::Recovering) ? To(now, State::Live) : Ignore(now);
    case LivePathEvent::LinkLost:
      return now.Is(State::Live) || now.Recovering(Why::NeverHeard) ? To(now, State::Recovering, Why::LinkLost)
                                                                     : Ignore(now);
    case LivePathEvent::Release:
    case LivePathEvent::Stop:
      return now.Is(State::Idle) ? Keep(now) : To(now, State::Idle);
  }
  return Ignore(now);
}

const char* LivePathStateName(const LiveSessionPath::State state) {
  switch (state) {
    case State::Idle:
      return "Idle";
    case State::Connecting:
      return "Connecting";
    case State::Live:
      return "Live";
    case State::Recovering:
      return "Recovering";
  }
  return "?";
}

const char* LivePathWhyName(const LiveSessionPath::Why why) {
  switch (why) {
    case Why::None:
      return "None";
    case Why::LinkLost:
      return "LinkLost";
    case Why::NeverHeard:
      return "NeverHeard";
  }
  return "?";
}

const char* LivePathEventName(const LivePathEvent event) {
  switch (event) {
    case LivePathEvent::Connect:
      return "Connect";
    case LivePathEvent::Connected:
      return "Connected";
    case LivePathEvent::Failed:
      return "Failed";
    case LivePathEvent::NeverHeard:
      return "NeverHeard";
    case LivePathEvent::Escalated:
      return "Escalated";
    case LivePathEvent::Migrated:
      return "Migrated";
    case LivePathEvent::LinkLost:
      return "LinkLost";
    case LivePathEvent::Release:
      return "Release";
    case LivePathEvent::Stop:
      return "Stop";
  }
  return "?";
}

} // namespace pp::live
