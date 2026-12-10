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

LiveSessionPath At(const State state, const Why why = Why::None) {
  LiveSessionPath path;
  path.state = state;
  path.why = why;
  path.transport = LivePathKind::Pair;
  return path;
}

LivePathFacts Allowed() {
  LivePathFacts facts;
  facts.allowed = true;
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

TEST(LiveSessionPathTest, AConnectNeedsThePathAllowedAndAPeerAndKeepsMediaThatRuns) {
  LivePathFacts facts = Allowed();
  facts.allowed = false;
  EXPECT_EQ(DecidePathStep(At(State::Idle), Event::Connect, facts).decision, Decision::Ignore) << "not armed";
  facts = Allowed();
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

TEST(LiveSessionPathTest, ASuccessTheProductDoesNotArmIsOnlyKeptOnALivePath) {
  LivePathFacts facts = Allowed();
  facts.allowed = false;
  EXPECT_EQ(DecidePathStep(At(State::Connecting), Event::Connected, facts).decision, Decision::Ignore);
  EXPECT_EQ(DecidePathStep(At(State::Live), Event::Connected, facts).decision, Decision::Keep);
}

} // namespace
} // namespace pp::live
