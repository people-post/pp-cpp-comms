// The session's path (live-sessions LS009 machine 2, S5e step 5): its one step as a table — every state against every
// event, then what the facts change.
#include "live/LiveSessionPath.h"

#include <gtest/gtest.h>

#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using State = LiveSessionPath::State;
using Why = LiveSessionPath::Why;
using Decision = LivePathDecision;
using Event = LivePathEvent;
using Take = LiveSessionPath::Take;

LiveSessionPath At(const State state, const Why why = Why::None) {
  LiveSessionPath path;
  path.state = state;
  path.why = why;
  path.transport = LivePathKind::Pair;
  return path;
}

LivePathFacts Allowed() {
  LivePathFacts facts;
  facts.peer_known = true;
  return facts;
}

struct Row {
  LiveSessionPath from;
  Event event;
  Decision decision;
  LiveSessionPath to; // the state after (== from unless a transition)
};

TEST(LiveSessionPathTest, EveryStateAgainstEveryEvent) {
  const LiveSessionPath idle = At(State::Idle);
  const LiveSessionPath connecting = At(State::Connecting);
  const LiveSessionPath live = At(State::Live);
  const LiveSessionPath link_lost = At(State::Recovering, Why::LinkLost);
  const LiveSessionPath never_heard = At(State::Recovering, Why::NeverHeard);
  const LiveSessionPath stopped = At(State::Stopped);
  const std::vector<Row> rows = {
      // Connect: a connect starts (or starts again) unless media for it runs already (facts below).
      {idle, Event::Connect, Decision::Transition, connecting},
      {connecting, Event::Connect, Decision::Transition, connecting},
      {live, Event::Connect, Decision::Transition, connecting},
      {link_lost, Event::Connect, Decision::Transition, connecting},
      {never_heard, Event::Connect, Decision::Transition, connecting},
      // Connected: media flows; a late success after a stop or a failure is nothing.
      {idle, Event::Connected, Decision::Ignore, idle},
      {connecting, Event::Connected, Decision::Transition, live},
      {live, Event::Connected, Decision::Keep, live},
      {link_lost, Event::Connected, Decision::Transition, live},
      {never_heard, Event::Connected, Decision::Transition, live},
      // Failed (a connect failure, K014's drop): nothing runs.
      {idle, Event::Failed, Decision::Ignore, idle},
      {connecting, Event::Failed, Decision::Transition, idle},
      {live, Event::Failed, Decision::Transition, idle},
      {link_lost, Event::Failed, Decision::Transition, idle},
      {never_heard, Event::Failed, Decision::Transition, idle},
      // NeverHeard: only a live path that sent for the grace and heard nothing.
      {idle, Event::NeverHeard, Decision::Ignore, idle},
      {connecting, Event::NeverHeard, Decision::Ignore, connecting},
      {live, Event::NeverHeard, Decision::Transition, never_heard},
      {link_lost, Event::NeverHeard, Decision::Ignore, link_lost},
      {never_heard, Event::NeverHeard, Decision::Ignore, never_heard},
      // Escalated: a never-heard (or live) path connects again onto another link.
      {idle, Event::Escalated, Decision::Ignore, idle},
      {connecting, Event::Escalated, Decision::Ignore, connecting},
      {live, Event::Escalated, Decision::Transition, connecting},
      {link_lost, Event::Escalated, Decision::Ignore, link_lost},
      {never_heard, Event::Escalated, Decision::Transition, connecting},
      // Migrated (k3): a live path stays live, a recovering one carries again; nothing else has a path to move.
      {idle, Event::Migrated, Decision::Ignore, idle},
      {connecting, Event::Migrated, Decision::Ignore, connecting},
      {live, Event::Migrated, Decision::Keep, live},
      {link_lost, Event::Migrated, Decision::Transition, live},
      {never_heard, Event::Migrated, Decision::Transition, live},
      // LinkLost (k4): a live (or never-heard) path waits for the transport's window.
      {idle, Event::LinkLost, Decision::Ignore, idle},
      {connecting, Event::LinkLost, Decision::Ignore, connecting},
      {live, Event::LinkLost, Decision::Transition, link_lost},
      {link_lost, Event::LinkLost, Decision::Ignore, link_lost},
      {never_heard, Event::LinkLost, Decision::Transition, link_lost},
      // Release: nothing runs here. Stop: stopped until a new connect.
      {idle, Event::Release, Decision::Keep, idle},
      {connecting, Event::Release, Decision::Transition, idle},
      {live, Event::Release, Decision::Transition, idle},
      {link_lost, Event::Release, Decision::Transition, idle},
      {never_heard, Event::Release, Decision::Transition, idle},
      {idle, Event::Stop, Decision::Transition, stopped},
      {connecting, Event::Stop, Decision::Transition, stopped},
      {live, Event::Stop, Decision::Transition, stopped},
      {link_lost, Event::Stop, Decision::Transition, stopped},
      {never_heard, Event::Stop, Decision::Transition, stopped},
      // Stopped: only a connect starts it again; late completions find it stopped.
      {stopped, Event::Connect, Decision::Transition, connecting},
      {stopped, Event::Connected, Decision::Ignore, stopped},
      {stopped, Event::Failed, Decision::Ignore, stopped},
      {stopped, Event::NeverHeard, Decision::Ignore, stopped},
      {stopped, Event::Escalated, Decision::Ignore, stopped},
      {stopped, Event::Migrated, Decision::Ignore, stopped},
      {stopped, Event::LinkLost, Decision::Ignore, stopped},
      {stopped, Event::Release, Decision::Keep, stopped},
      {stopped, Event::Stop, Decision::Keep, stopped},
  };
  for (const Row& row : rows) {
    const LivePathStep step = DecidePathStep(row.from, row.event, Allowed());
    EXPECT_EQ(step.decision, row.decision) << LivePathStateName(row.from.state) << "/" << LivePathWhyName(row.from.why)
                                           << " + " << LivePathEventName(row.event);
    EXPECT_EQ(step.next, row.to) << LivePathStateName(row.from.state) << "/" << LivePathWhyName(row.from.why) << " + "
                                 << LivePathEventName(row.event) << " -> " << LivePathStateName(step.next.state);
  }
}

TEST(LiveSessionPathTest, AConnectNeedsAPeerAndKeepsMediaThatRuns) {
  LivePathFacts facts = Allowed();
  facts.peer_known = false;
  EXPECT_EQ(DecidePathStep(At(State::Idle), Event::Connect, facts).decision, Decision::Ignore) << "nobody to dial";
  facts = Allowed();
  facts.media_live = true;
  for (const LiveSessionPath& running :
       {At(State::Live), At(State::Connecting), At(State::Recovering, Why::NeverHeard)}) {
    EXPECT_EQ(DecidePathStep(running, Event::Connect, facts).decision, Decision::Keep) << "media for it runs";
  }
  EXPECT_EQ(DecidePathStep(At(State::Recovering, Why::LinkLost), Event::Connect, facts).decision, Decision::Transition)
      << "a lost link connects again";
  const LivePathStep started = DecidePathStep(At(State::Idle), Event::Connect, Allowed());
  EXPECT_EQ(started.next.transport, LivePathKind::Pair);
}

// The relay's half (S5e step 5b): a take is data, on Connecting(relay) or beside the live pair (the 2 → 3 move); it
// supersedes a pair still connecting (LS009 change 7); once seated the relay carries, and the pair's events no longer
// apply.
LiveSessionPath OnRelay(const State state, const Why why = Why::None, const Take take = Take::None) {
  LiveSessionPath path = At(state, why);
  path.transport = LivePathKind::RelaySeat;
  path.take = take;
  return path;
}

LiveSessionPath WithTake(LiveSessionPath path, const Take take) {
  path.take = take;
  return path;
}

LivePathFacts ByRelay() {
  LivePathFacts facts = Allowed();
  facts.by = LivePathKind::RelaySeat;
  return facts;
}

TEST(LiveSessionPathTest, TheRelaysEventsAgainstEveryState) {
  const LiveSessionPath idle = At(State::Idle);
  const LiveSessionPath live = At(State::Live);
  const LiveSessionPath connecting = At(State::Connecting);
  const LiveSessionPath stopped = At(State::Stopped);
  const std::vector<Row> rows = {
      // A take with nothing running connects on the relay.
      {idle, Event::RelayWait, Decision::Transition, OnRelay(State::Connecting, Why::None, Take::Waiting)},
      {idle, Event::RelayAttach, Decision::Transition, OnRelay(State::Connecting, Why::None, Take::Attach)},
      {stopped, Event::RelayMove, Decision::Transition, OnRelay(State::Connecting, Why::None, Take::Move)},
      // Beside the pair that runs, it is data.
      {live, Event::RelayMove, Decision::Transition, WithTake(live, Take::Move)},
      {connecting, Event::RelayAttach, Decision::Transition, OnRelay(State::Connecting, Why::None, Take::Attach)},
      {WithTake(live, Take::Attach), Event::RelayAttach, Decision::Keep, WithTake(live, Take::Attach)},
      // On the relay: a newer take while connecting replaces the old; seated, an attach is kept, a move connects.
      {OnRelay(State::Connecting, Why::None, Take::Waiting), Event::RelayAttach, Decision::Transition,
       OnRelay(State::Connecting, Why::None, Take::Attach)},
      {OnRelay(State::Live), Event::RelayAttach, Decision::Transition,
       OnRelay(State::Connecting, Why::None, Take::Attach)}, // its seat no longer carries (facts below)
      {OnRelay(State::Live), Event::RelayMove, Decision::Transition, OnRelay(State::Connecting, Why::None, Take::Move)},
      {OnRelay(State::Recovering, Why::SeatLost), Event::RelayAttach, Decision::Transition,
       OnRelay(State::Connecting, Why::None, Take::Attach)},
      // Seated: the relay carries (from the pair too); never after a stop.
      {WithTake(live, Take::Move), Event::Seated, Decision::Transition, OnRelay(State::Live)},
      {OnRelay(State::Connecting, Why::None, Take::Attach), Event::Seated, Decision::Transition, OnRelay(State::Live)},
      {OnRelay(State::Recovering, Why::SeatLost), Event::Seated, Decision::Transition, OnRelay(State::Live)},
      {OnRelay(State::Live), Event::Seated, Decision::Keep, OnRelay(State::Live)},
      {stopped, Event::Seated, Decision::Ignore, stopped},
      {idle, Event::Seated, Decision::Transition, OnRelay(State::Live)}, // a seat that carries: the relay carries
      // Lost, or unheard (the cut-off): it recovers on the relay.
      {OnRelay(State::Live), Event::SeatLost, Decision::Transition, OnRelay(State::Recovering, Why::SeatLost)},
      {OnRelay(State::Live), Event::NeverHeard, Decision::Transition, OnRelay(State::Recovering, Why::NeverHeard)},
      // The seat lost after the session went quiet (its first sign: a relay that died goes silent before its transport
      // is found lost) is the seat's: the reason is the transport, as on the pair (the comms lab's C8).
      {OnRelay(State::Recovering, Why::NeverHeard), Event::SeatLost, Decision::Transition,
       OnRelay(State::Recovering, Why::SeatLost)},
      {OnRelay(State::Recovering, Why::SeatLost), Event::NeverHeard, Decision::Ignore,
       OnRelay(State::Recovering, Why::SeatLost)},
      {live, Event::SeatLost, Decision::Ignore, live},
      // Given up: the relay's connect idles; a take beside the pair ends, the pair carries on.
      {OnRelay(State::Connecting, Why::None, Take::Waiting), Event::RelayGaveUp, Decision::Transition,
       OnRelay(State::Idle)},
      {WithTake(live, Take::Attach), Event::RelayGaveUp, Decision::Transition, live},
      {OnRelay(State::Live), Event::RelayGaveUp, Decision::Ignore, OnRelay(State::Live)},
      // A stop from the relay stops the session.
      {OnRelay(State::Live), Event::Stop, Decision::Transition, OnRelay(State::Stopped)},
  };
  for (const Row& row : rows) {
    const LivePathStep step = DecidePathStep(row.from, row.event, ByRelay());
    EXPECT_EQ(step.decision, row.decision)
        << LivePathStateName(row.from.state) << " + " << LivePathEventName(row.event);
    EXPECT_EQ(step.next, row.to) << LivePathStateName(row.from.state) << " + " << LivePathEventName(row.event) << " -> "
                                 << LivePathStateName(step.next.state) << "/" << LivePathTakeName(step.next.take);
  }
  LivePathFacts seated = ByRelay();
  seated.media_live = true;
  EXPECT_EQ(DecidePathStep(OnRelay(State::Live), Event::RelayAttach, seated).decision, Decision::Keep)
      << "seated on it already";
  EXPECT_EQ(DecidePathStep(OnRelay(State::Live), Event::RelayMove, seated).next,
            OnRelay(State::Connecting, Why::None, Take::Move))
      << "a move goes to the next relay";
  EXPECT_TRUE(DecidePathStep(connecting, Event::RelayAttach, ByRelay()).supersedes_pair)
      << "the pair's connect in progress lets go (LS009 change 7)";
  EXPECT_FALSE(DecidePathStep(live, Event::RelayMove, ByRelay()).supersedes_pair) << "a live pair carries the move";
  EXPECT_FALSE(DecidePathStep(idle, Event::RelayWait, ByRelay()).supersedes_pair);
}

TEST(LiveSessionPathTest, ThePairsEventsAfterTheRelayCarriesAreIgnored) {
  for (const LiveSessionPath& relay : {OnRelay(State::Live), OnRelay(State::Recovering, Why::SeatLost)}) {
    for (const Event event : {Event::Connect, Event::Connected, Event::Failed, Event::NeverHeard, Event::Escalated,
                              Event::Migrated, Event::LinkLost}) {
      EXPECT_EQ(DecidePathStep(relay, event, Allowed()).decision, Decision::Ignore) << LivePathEventName(event);
    }
    EXPECT_EQ(DecidePathStep(relay, Event::Release, Allowed()).decision, Decision::Keep) << "the pair let go already";
  }
}

TEST(LiveSessionPathTest, ThePairEndingHandsARunningMoveToTheRelay) {
  // The live pair lost during the 2 → 3 move: the move goes on; a released pair leaves the take running.
  const LiveSessionPath moving = WithTake(At(State::Live), Take::Move);
  EXPECT_EQ(DecidePathStep(moving, Event::Failed, Allowed()).next, OnRelay(State::Connecting, Why::None, Take::Move));
  EXPECT_EQ(DecidePathStep(moving, Event::Release, Allowed()).next, OnRelay(State::Connecting, Why::None, Take::Move));
  EXPECT_EQ(DecidePathStep(At(State::Live), Event::Release, Allowed()).next, At(State::Idle))
      << "no take: nothing runs";
  // Once the relay is in play the pair does not start, nor connect again beside a move (LS009 change 7).
  EXPECT_EQ(DecidePathStep(OnRelay(State::Connecting, Why::None, Take::Waiting), Event::Connect, Allowed()).decision,
            Decision::Ignore);
  EXPECT_EQ(DecidePathStep(moving, Event::Connect, Allowed()).decision, Decision::Ignore);
  EXPECT_EQ(DecidePathStep(moving, Event::Escalated, Allowed()).decision, Decision::Ignore);
}

} // namespace
} // namespace pp::live
