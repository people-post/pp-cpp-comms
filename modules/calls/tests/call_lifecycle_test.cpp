#include "calls/LiveCall.h"

#include <gtest/gtest.h>

#include <string>
#include "live/testing/SessionPaths.h"
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using live_testing::PairPathAt;
using live_testing::RelayPathAt;
using State = LiveSessionPath::State;
using Take = LiveSessionPath::Take;

// V037: what the device shows (State = phase, Status = the call's media) is projected from its calls.
class CallLifecycleTest : public ::testing::Test {
protected:
  void Answered(const std::string& call_id) {
    live_.AdmitInvited(call_id, {"account:peer"});
    live_.MarkAccepting(call_id);
    live_.MarkJoined(call_id);
  }
  LiveCalls live_;
};

TEST_F(CallLifecycleTest, AnswererRingsAcceptsPicksItsPathAndGoesLive) {
  EXPECT_EQ(live_.Phase(), CallPhase::Idle);
  live_.AdmitInvited("call:a", {"account:peer"});
  EXPECT_EQ(live_.Phase(), CallPhase::Ringing);
  EXPECT_EQ(live_.Status(), CallMediaStatus::None) << "a ring is not the active call";

  live_.MarkAccepting("call:a");
  EXPECT_EQ(live_.Phase(), CallPhase::Accepting);
  EXPECT_EQ(live_.AcceptingCallId(), "call:a");

  live_.MarkJoined("call:a");
  EXPECT_EQ(live_.Phase(), CallPhase::JoinedLocal);
  EXPECT_EQ(live_.Status(), CallMediaStatus::None) << "deciding its path: nothing to show yet";
  EXPECT_EQ(live_.ArmedPlanner(), CallArmedPlanner::Lifecycle) << "deciding arms no path planner yet";
  EXPECT_FALSE(live_.AllowsDirectPath());
  EXPECT_FALSE(live_.AllowsHopPath());

  live_.NotePath("call:a", CallMediaPath::Direct); // the join's pick (LS009 change 8)
  EXPECT_EQ(live_.Phase(), CallPhase::MediaConnecting);
  EXPECT_EQ(live_.Status(), CallMediaStatus::Connecting) << "the 1:1 path arms";
  EXPECT_TRUE(live_.AllowsDirectPath());

  live_.NoteSessionPath("call:a", PairPathAt(State::Live));
  EXPECT_EQ(live_.Phase(), CallPhase::InCall);
  EXPECT_EQ(live_.Status(), CallMediaStatus::Live);
  // k4: losing the path mid-call shows Reconnecting under InCall, never back to Connecting.
  live_.NoteSessionPath("call:a", PairPathAt(State::Recovering, LiveSessionPath::Why::LinkLost));
  EXPECT_EQ(live_.Phase(), CallPhase::InCall);
  EXPECT_EQ(live_.Status(), CallMediaStatus::Reconnecting);
}
TEST_F(CallLifecycleTest, PlacedCallRingsOutUntilAnsweredAndKeepsARunningPath) {
  live_.AdmitPlaced("call:out", {"account:peer"});
  live_.NoteOutboundStarted("call:out");
  EXPECT_EQ(live_.Phase(), CallPhase::OutboundCalling);
  EXPECT_EQ(live_.Status(), CallMediaStatus::None);

  // A fast accept can start the 1:1 path first: OutboundStarted must not regress it.
  live_.NotePath("call:out", CallMediaPath::Direct);
  live_.NoteSessionPath("call:out", PairPathAt(State::Connecting));
  live_.NoteOutboundStarted("call:out");
  EXPECT_EQ(live_.Status(), CallMediaStatus::Connecting);
  EXPECT_EQ(live_.Phase(), CallPhase::OutboundCalling) << "nobody answered yet";

  live_.MarkJoined("call:out"); // the peer answered
  EXPECT_EQ(live_.Phase(), CallPhase::MediaConnecting);
  live_.NoteSessionPath("call:out", PairPathAt(State::Live));
  EXPECT_EQ(live_.Phase(), CallPhase::InCall);
}
// LS009 change 1: a call's media failure is kept as its end record once it closes (MediaUnavailable), and the last
// call that ended on one stays findable for the app's failed page.
TEST_F(CallLifecycleTest, AFailedCallKeepsItsFailureAsItsEndRecord) {
  Answered("call:f");
  live_.RequestDirectArming("call:f");
  LiveCallFailure failure;
  failure.kind = CallMediaErrorKind::ConnectTimeout;
  failure.missing_mic = true;
  live_.NoteMediaFailure("call:f", failure);
  EXPECT_EQ(live_.LastFailed(), nullptr) << "still open: not an ended call yet";
  live_.Close("call:f", LiveCallEndReason::MediaUnavailable);
  const LiveCall* failed = live_.LastFailed();
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->Id(), "call:f");
  EXPECT_EQ(failed->EndReason(), LiveCallEndReason::MediaUnavailable);
  ASSERT_TRUE(failed->Failure());
  EXPECT_EQ(*failed->Failure(), failure);

  Answered("call:g");
  live_.Close("call:g", LiveCallEndReason::LocalLeave);
  EXPECT_EQ(live_.LastFailed(), failed) << "a later ordinary end keeps it";
  Answered("call:f");
  EXPECT_EQ(live_.LastFailed(), nullptr) << "re-admitted: no end record";
}

TEST_F(CallLifecycleTest, ADirectStreamHandedToTheHopWaitsForItNotConnected) {
  Answered("call:h");
  live_.RequestDirectArming("call:h");
  live_.NoteSessionPath("call:h", PairPathAt(State::Live));
  ASSERT_EQ(live_.Status(), CallMediaStatus::Live);
  // The 1:1 stream ends because the call moves onto the hop, not attached yet: the pair lets go.
  live_.NoteSessionPath("call:h", PairPathAt(State::Idle));
  live_.NoteDirectHandedToHop("call:h");
  EXPECT_EQ(live_.Status(), CallMediaStatus::Connecting) << "nothing is live until the hop attaches";
  EXPECT_EQ(live_.Take(), Take::Waiting) << "waiting for its relay";
  EXPECT_EQ(live_.Phase(), CallPhase::InCall) << "it was live: the call goes on, waiting";

  live_.NoteSessionPath("call:h", RelayPathAt(State::Connecting, Take::Attach));
  EXPECT_EQ(live_.Take(), Take::Attach);
  live_.NoteSessionPath("call:h", RelayPathAt(State::Live));
  EXPECT_EQ(live_.Status(), CallMediaStatus::Live);
}
TEST_F(CallLifecycleTest, TheCallTimerCountsTheCallThroughAReconnect) {
  Answered("call:t");
  EXPECT_EQ(live_.Active()->MediaProgress().live_since_ms, 0) << "never live yet";
  live_.RequestDirectArming("call:t");
  live_.NoteMediaConnected("call:t");
  const int64_t since = live_.Active()->MediaProgress().live_since_ms;
  EXPECT_GT(since, 0);
  live_.NoteSessionPath("call:t", PairPathAt(State::Recovering, LiveSessionPath::Why::LinkLost));
  EXPECT_EQ(live_.Active()->MediaProgress().live_since_ms, since) << "\"was connected\" outlives the reconnect";
  live_.NoteMediaConnected("call:t");
  EXPECT_EQ(live_.Active()->MediaProgress().live_since_ms, since) << "the timer does not restart";
}

TEST_F(CallLifecycleTest, TheRelayHavingTheCallArmsTheGroupPathOnly) {
  Answered("call:g");
  live_.NoteSessionPath("call:g", RelayPathAt(State::Connecting, Take::Waiting));
  EXPECT_EQ(live_.Status(), CallMediaStatus::Connecting);
  EXPECT_EQ(live_.Take(), Take::Waiting);
  EXPECT_TRUE(live_.AllowsHopPath());
  EXPECT_FALSE(live_.AllowsDirectPath());
  EXPECT_FALSE(live_.SoftMigrateMayArm()) << "no SoftMigrate over a hop in progress";
  EXPECT_EQ(live_.ArmedPlanner(), CallArmedPlanner::Topology);

  live_.NoteSessionPath("call:g", RelayPathAt(State::Live));
  EXPECT_EQ(live_.Status(), CallMediaStatus::Live);
  EXPECT_EQ(live_.Phase(), CallPhase::InCall);
  live_.NoteSessionPath("call:g", RelayPathAt(State::Stopped));
  EXPECT_EQ(live_.Path(), CallMediaPath::Hop) << "hop for good";
}
TEST_F(CallLifecycleTest, DirectArmingRequestHonouredWhileSettingUpOnly) {
  live_.AdmitPlaced("call:o", {"account:peer"});
  live_.NoteOutboundStarted("call:o");
  live_.RequestDirectArming("call:o");
  EXPECT_EQ(live_.Path("call:o"), CallMediaPath::Undecided) << "an unanswered outbound call does not arm";
  live_.MarkJoined("call:o");
  live_.RequestDirectArming("call:o");
  EXPECT_EQ(live_.Status(), CallMediaStatus::Connecting);
  EXPECT_TRUE(live_.AllowsDirectPath());

  live_.Close("call:o", LiveCallEndReason::LocalLeave);
  Answered("call:i");
  live_.NoteSessionPath("call:i", RelayPathAt(State::Live));
  live_.RequestDirectArming("call:i");
  EXPECT_EQ(live_.Path("call:i"), CallMediaPath::Hop) << "an InCall call never re-arms Direct";
}
TEST_F(CallLifecycleTest, CancelGenerationBumpsOnADecisionAndOnClose) {
  const uint64_t start = live_.MediaCancelGen();
  Answered("call:c"); // Deciding
  const uint64_t deciding = live_.MediaCancelGen();
  EXPECT_GT(deciding, start);
  live_.NoteOutboundStarted("call:c");
  EXPECT_EQ(live_.MediaCancelGen(), deciding) << "still setting up is not a new decision";
  live_.Close("call:c", LiveCallEndReason::RemoteEnded);
  EXPECT_GT(live_.MediaCancelGen(), deciding) << "late path work for a closed call aborts";
}

TEST_F(CallLifecycleTest, TheActiveCallIsShownOverARingAndTheRingAfterIt) {
  Answered("call:in");
  live_.NoteMediaConnected("call:in");
  live_.AdmitInvited("call:ring", {"account:other"});
  EXPECT_EQ(live_.Phase(), CallPhase::InCall) << "a second ring does not take over the screen";
  ASSERT_NE(live_.Shown(), nullptr);
  EXPECT_EQ(live_.Shown()->Id(), "call:in");

  live_.Close("call:in", LiveCallEndReason::RemoteEnded);
  EXPECT_EQ(live_.Phase(), CallPhase::Ringing);
  EXPECT_EQ(live_.Shown()->Id(), "call:ring");
  live_.Close("call:ring", LiveCallEndReason::Declined);
  EXPECT_EQ(live_.Phase(), CallPhase::Idle);
  EXPECT_EQ(live_.Shown(), nullptr);
}

TEST_F(CallLifecycleTest, EventsForClosedOrUnknownCallsChangeNothing) {
  Answered("call:x");
  live_.Close("call:x", LiveCallEndReason::LocalLeave);
  live_.NoteMediaConnected("call:x");
  live_.NoteMediaFailure("call:unknown", LiveCallFailure{});
  EXPECT_EQ(live_.Phase(), CallPhase::Idle);
  EXPECT_EQ(live_.Status(), CallMediaStatus::None);
  EXPECT_TRUE(live_.Find("call:x")->MediaProgress().setting_up) << "a closed call keeps its last";
}

TEST_F(CallLifecycleTest, EveryChangeToWhatIsShownIsAnnounced) {
  int changes = 0;
  live_.SetOnChanged([&]() { ++changes; });
  live_.AdmitInvited("call:n", {"account:peer"});
  EXPECT_EQ(changes, 1);
  live_.MarkAccepting("call:n");
  live_.MarkJoined("call:n");
  live_.RequestDirectArming("call:n");
  live_.NoteMediaConnected("call:n");
  live_.Close("call:n", LiveCallEndReason::LocalLeave);
  EXPECT_EQ(changes, 6);
}

} // namespace
} // namespace pp::calls
