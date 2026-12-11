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

LiveSessionPath::Take TakeOf(const LivePathEvent event) {
  switch (event) {
    case LivePathEvent::RelayWait:
      return LiveSessionPath::Take::Waiting;
    case LivePathEvent::RelayAttach:
      return LiveSessionPath::Take::Attach;
    case LivePathEvent::RelayMove:
      return LiveSessionPath::Take::Move;
    default:
      return LiveSessionPath::Take::None;
  }
}

/** A step that changes the path's data (not its state) is a transition too: its owner reports it. */
LivePathStep WithTake(const LiveSessionPath& now, const LiveSessionPath::Take take) {
  if (now.take == take) {
    return Keep(now);
  }
  LiveSessionPath next = now;
  next.take = take;
  return LivePathStep{LivePathDecision::Transition, next};
}

/** Nothing runs on the pair any more: a take beside it (the 2 → 3 move) carries on as Connecting(relay). */
LivePathStep PairEnds(const LiveSessionPath& now) {
  if (now.take != LiveSessionPath::Take::None) {
    LivePathStep step = To(now, State::Connecting);
    step.next.transport = LivePathKind::RelaySeat;
    return step;
  }
  return To(now, State::Idle);
}

LivePathStep RelayStep(const LiveSessionPath& now, const LivePathEvent event, const LivePathFacts& facts) {
  const bool on_relay = now.On(LivePathKind::RelaySeat);
  switch (event) {
    case LivePathEvent::RelayWait:
    case LivePathEvent::RelayAttach:
    case LivePathEvent::RelayMove: {
      const LiveSessionPath::Take take = TakeOf(event);
      if (on_relay && now.Is(State::Live) && facts.media_live && event != LivePathEvent::RelayMove) {
        return Keep(now); // seated on it already
      }
      if (now.On(LivePathKind::Pair) && (now.Is(State::Live) || now.Is(State::Recovering))) {
        return WithTake(now, take); // the pair carries while the seat is taken (the 2 → 3 move, make-before-break)
      }
      if (on_relay && now.Is(State::Connecting)) {
        return WithTake(now, take);
      }
      LivePathStep step = To(now, State::Connecting);
      step.next.transport = LivePathKind::RelaySeat;
      step.next.take = take;
      step.supersedes_pair = now.On(LivePathKind::Pair) && now.Is(State::Connecting); // LS009 change 7
      return step;
    }
    case LivePathEvent::Seated: {
      if (now.Is(State::Stopped)) {
        return Ignore(now); // a late seat after a stop
      }
      if (on_relay && now.Is(State::Live)) {
        return Keep(now);
      }
      LivePathStep step = To(now, State::Live);
      step.next.transport = LivePathKind::RelaySeat;
      step.next.take = LiveSessionPath::Take::None;
      return step;
    }
    case LivePathEvent::SeatLost:
      // From Live, or from the quiet a lost seat shows first (a dead relay goes silent before its transport is found
      // lost): the transport is the reason, as LinkLost is on the pair.
      return on_relay && (now.Is(State::Live) || now.Recovering(Why::NeverHeard))
                 ? To(now, State::Recovering, Why::SeatLost)
                 : Ignore(now);
    case LivePathEvent::NeverHeard:
      return on_relay && now.Is(State::Live) ? To(now, State::Recovering, Why::NeverHeard) : Ignore(now);
    case LivePathEvent::RelayGaveUp:
      if (on_relay && now.Is(State::Connecting)) {
        LivePathStep step = To(now, State::Idle);
        step.next.take = LiveSessionPath::Take::None;
        return step;
      }
      return now.On(LivePathKind::Pair) && now.take != LiveSessionPath::Take::None
                 ? WithTake(now, LiveSessionPath::Take::None)
                 : Ignore(now);
    default:
      return Ignore(now); // the pair's events are not the seat's
  }
}

} // namespace

LivePathStep DecidePathStep(const LiveSessionPath& now, const LivePathEvent event, const LivePathFacts& facts) {
  // Either executor: a stop stops the session.
  if (event == LivePathEvent::Stop) {
    if (now.Is(State::Stopped)) {
      return Keep(now);
    }
    LivePathStep step = To(now, State::Stopped);
    step.next.take = LiveSessionPath::Take::None;
    return step;
  }
  if (facts.by == LivePathKind::RelaySeat) {
    return RelayStep(now, event, facts);
  }
  // The pair's events. Once the relay carries, they no longer apply (V050: the bytes never go back to the pair).
  const bool relay_carries = now.On(LivePathKind::RelaySeat) && (now.Is(State::Live) || now.Is(State::Recovering));
  if (relay_carries) {
    return event == LivePathEvent::Release ? Keep(now) : Ignore(now);
  }
  const bool on_pair = now.On(LivePathKind::Pair);
  switch (event) {
    case LivePathEvent::Connect: {
      if (now.RelayInPlay()) {
        return Ignore(now); // the relay supersedes the pair (LS009 change 7)
      }
      if (on_pair && facts.media_live &&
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
    case LivePathEvent::Release:
      if (!on_pair || !now.Runs()) {
        return Keep(now);
      }
      return PairEnds(now);
    default:
      break;
  }
  if (!on_pair) {
    return Ignore(now); // the pair is not what runs
  }
  switch (event) {
    case LivePathEvent::Connected:
      if (!now.Runs()) {
        return Ignore(now); // a late success after a stop or a failure
      }
      return now.Is(State::Live) ? Keep(now) : To(now, State::Live);
    case LivePathEvent::Failed:
      return now.Runs() ? PairEnds(now) : Ignore(now);
    case LivePathEvent::NeverHeard:
      return now.Is(State::Live) ? To(now, State::Recovering, Why::NeverHeard) : Ignore(now);
    case LivePathEvent::Escalated:
      if (now.take != LiveSessionPath::Take::None) {
        return Ignore(now); // the relay's move takes the call: the pair does not connect again beside it
      }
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
    default:
      return Ignore(now); // the relay's events are not the pair's
  }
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
    case State::Stopped:
      return "Stopped";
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
    case Why::SeatLost:
      return "SeatLost";
  }
  return "?";
}

const char* LivePathTakeName(const LiveSessionPath::Take take) {
  switch (take) {
    case LiveSessionPath::Take::None:
      return "None";
    case LiveSessionPath::Take::Waiting:
      return "Waiting";
    case LiveSessionPath::Take::Attach:
      return "Attach";
    case LiveSessionPath::Take::Move:
      return "Move";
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
    case LivePathEvent::RelayWait:
      return "RelayWait";
    case LivePathEvent::RelayAttach:
      return "RelayAttach";
    case LivePathEvent::RelayMove:
      return "RelayMove";
    case LivePathEvent::Seated:
      return "Seated";
    case LivePathEvent::SeatLost:
      return "SeatLost";
    case LivePathEvent::RelayGaveUp:
      return "RelayGaveUp";
  }
  return "?";
}

} // namespace pp::live
