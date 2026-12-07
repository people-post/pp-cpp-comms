// The group path's decisions as people join a call (CallHopPath runs the outcomes).
#include "calls/CallHopJoinLogic.h"
#include "live/LiveRelayPlanner.h"

#include <gtest/gtest.h>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

TEST(CallHopJoinLogicTest, TheGroupPathServesOneCallAtATime) {
  HopActiveCallInput in;
  EXPECT_FALSE(IsHopActiveCall(in)) << "no call id";
  in.call_id = "call:a";
  in.call_session_active = true;
  EXPECT_TRUE(IsHopActiveCall(in)) << "its session is active and nothing else holds the path";

  in.flight_call_id = "call:b";
  EXPECT_FALSE(IsHopActiveCall(in)) << "a migrate in flight for another call is exclusive";
  in.flight_call_id = "call:a";
  in.call_session_active = false;
  EXPECT_TRUE(IsHopActiveCall(in)) << "and so is one for this call, whatever the store says";
  in.flight_call_id.clear();

  in.attach_wait_call_id = "call:b";
  EXPECT_FALSE(IsHopActiveCall(in));
  in.attach_wait_call_id.clear();

  in.call_session_active = true;
  in.seat_bound = true;
  in.seat_bound_call_id = "call:b";
  EXPECT_FALSE(IsHopActiveCall(in)) << "the seat holds another call: a zombie Active row is not ours";
  in.seat_bound_call_id.clear();
  EXPECT_TRUE(IsHopActiveCall(in)) << "a bound seat with no call leaves it to the store";
  in.seat_bound_to_call = true;
  in.call_session_active = false;
  EXPECT_TRUE(IsHopActiveCall(in)) << "the seat's bind is the media-active answer";

  HopActiveCallInput guest;
  guest.call_id = "call:a";
  guest.call_session_active = true;
  guest.guest_call_id = "call:b";
  guest.guest_session_active = true;
  EXPECT_FALSE(IsHopActiveCall(guest)) << "no seat: another call's live guest attach is exclusive";
  guest.guest_session_active = false;
  EXPECT_TRUE(IsHopActiveCall(guest)) << "unless that call ended";
}

TEST(CallHopJoinLogicTest, OurAcceptStaysDirectUntilThreeJoined) {
  EXPECT_EQ(DecideLocalAcceptHop(2, true), LocalAcceptHopAction::StayDirect) << "a hint never makes 1:1 a group";
  EXPECT_EQ(DecideLocalAcceptHop(3, true), LocalAcceptHopAction::AttachToInviteHint);
  EXPECT_EQ(DecideLocalAcceptHop(3, false), LocalAcceptHopAction::JoinGroup);
  // V053: a group call on its hop, joined back at two (someone was waiting alone): join it there.
  EXPECT_EQ(DecideLocalAcceptHop(2, true, /*group_call=*/true), LocalAcceptHopAction::AttachToInviteHint);
  EXPECT_EQ(DecideLocalAcceptHop(2, false, /*group_call=*/true), LocalAcceptHopAction::StayDirect);

  JoinWithoutHintInput in;
  EXPECT_EQ(DecideJoinWithoutHint(in), JoinWithoutHintAction::WaitForAttach) << "phones wait for the owner";
  in.may_prefer_local_hop = true;
  EXPECT_EQ(DecideJoinWithoutHint(in), JoinWithoutHintAction::PickHop);
  in.flight_busy_for_call = true;
  EXPECT_EQ(DecideJoinWithoutHint(in), JoinWithoutHintAction::KeepFlight) << "an inbound attach raced the accept";
  in.on_hop_for_call = true;
  EXPECT_EQ(DecideJoinWithoutHint(in), JoinWithoutHintAction::AlreadyOnHop);
}

TEST(CallHopJoinLogicTest, APeersAcceptOfOurCall) {
  RemoteAcceptHopInput in;
  in.n_joined = 3;
  EXPECT_EQ(DecideRemoteAcceptHop(in), RemoteAcceptHopAction::IgnoreNotActive) << "a stale call";
  in.active_call = true;
  in.n_joined = 2;
  EXPECT_EQ(DecideRemoteAcceptHop(in), RemoteAcceptHopAction::StayDirect);
  in.n_joined = 3;
  EXPECT_EQ(DecideRemoteAcceptHop(in), RemoteAcceptHopAction::ResolveAndMigrate);
  in.migrate_in_flight = true;
  EXPECT_EQ(DecideRemoteAcceptHop(in), RemoteAcceptHopAction::JoinFlight) << "no second resolve or migrate";
  in.on_hop_for_call = true;
  EXPECT_EQ(DecideRemoteAcceptHop(in), RemoteAcceptHopAction::RefreshOnHop);
  in.migrate_in_flight = false;
  in.n_joined = 2;
  EXPECT_EQ(DecideRemoteAcceptHop(in), RemoteAcceptHopAction::RefreshOnHop)
      << "V053: on the hop, a call stays there when someone rejoins one waiting alone";
}

TEST(CallHopJoinLogicTest, TheRosterMigratesOnlyAFirstGroup) {
  JoinedCountHopInput in;
  in.n_joined = 2;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::None);
  in.n_joined = 3;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::Migrate);
  in.planned_hop = true;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::Migrate)
      << "another member's joiner: its roster is all we see";
  in.initiator_awaits_own_invitee = true;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::AwaitJoinerAccept) << "its accept carries the hop report";
  in.has_sfu_hint = true;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::None) << "the call already has its hop";
  in.attach_wait_for_call = true;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::SkipAttachWait);
  in.migrate_in_flight = true;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::SkipInFlight);
  in.on_hop_for_call = true;
  EXPECT_EQ(DecideJoinedCountHop(in), JoinedCountHopAction::SyncSubscriptions);
}

// #380: a late accepter that took a group call for 1:1 and failed its direct attempt still takes the
// hop's attach; a 1:1 call that failed does not.
TEST(CallHopJoinLogicTest, AGroupCallWhoseDirectAttemptFailedTakesTheHop) {
  InboundAttachInput in;
  in.active_call = true;
  in.status_allows_hop = false; // Status Failed
  in.direct_failed = true;
  in.n_joined = 3;
  in.attach_wait_for_call = true;
  EXPECT_TRUE(ExpectsGroupAttach(in));
  in.n_joined = 2;
  EXPECT_FALSE(ExpectsGroupAttach(in)) << "a failed 1:1 call stays off the hop";
  in.n_joined = 3;
  in.direct_failed = false;
  EXPECT_FALSE(ExpectsGroupAttach(in)) << "a live direct path is not displaced";

  LiveRelayPlannerApplyContext ctx;
  ctx.allows_relay_path = false;
  ctx.direct_failed = true;
  ctx.should_arm_relay = true;
  const auto out =
      DecideLiveRelayPlannerPhase(LiveRelayPlannerPhase::Idle, LiveRelayPlannerEvent::RelayAttachInbound, ctx);
  EXPECT_EQ(out.decision, LiveRelayPlannerDecision::Transition);
  EXPECT_EQ(out.next, LiveRelayPlannerPhase::Attaching);
  ctx.should_arm_relay = false;
  EXPECT_EQ(
      DecideLiveRelayPlannerPhase(LiveRelayPlannerPhase::Idle, LiveRelayPlannerEvent::RelayAttachInbound, ctx).decision,
      LiveRelayPlannerDecision::Ignore);
}

TEST(CallHopJoinLogicTest, AStrayAttachNeverTakesA1To1Call) {
  InboundAttachInput in;
  in.active_call = true;
  in.status_allows_hop = true;
  in.n_joined = 2;
  EXPECT_FALSE(ExpectsGroupAttach(in));
  in.attach_wait_for_call = true;
  EXPECT_TRUE(ExpectsGroupAttach(in)) << "we wait for it";
  in.status_allows_hop = false;
  EXPECT_FALSE(ExpectsGroupAttach(in)) << "the call's Status arms the direct path";
  in.status_allows_hop = true;
  in.attach_wait_for_call = false;
  in.n_joined = 3;
  EXPECT_TRUE(ExpectsGroupAttach(in));
  in.active_call = false;
  EXPECT_FALSE(ExpectsGroupAttach(in));
}

TEST(CallHopJoinLogicTest, AJoinersHopFailure) {
  HopFailureInput in;
  in.guest = "account:g";
  in.owner = {HopHintOwnerAction::RePick, "hop:x"};
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::Ignore) << "only the owner answers";
  in.sticky_initiator = true;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::Repick);
  in.migrate_in_flight = true;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::Coalesce);
  in.on_pick = true;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefanOut) << "already there: no second detach";
  in.may_leave_prefer_local = false;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefuseGuest);
  in.may_leave_prefer_local = true;
  in.owner = {HopHintOwnerAction::RefuseGuest, ""};
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefuseGuest) << "no hop serves the joiner and the group";
  in.owner = {HopHintOwnerAction::RePick, "hop:x"};
  in.already_moved_guest_to_failed_hop = true;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefuseGuest) << "one hop change per joiner";
  in.guest.clear();
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::Ignore) << "nobody to refuse";
}

// 2026-12-06 lab nightly (group_call_on_the_road): a phone handing over failed its attach on the hop the group was on and
// had no other to offer. The owner sends it back to that hop, a few times, before it refuses it.
TEST(CallHopJoinLogicTest, AJoinerThatFailedOnOurWorkingHopIsSentBackBeforeARefusal) {
  HopFailureInput in;
  in.sticky_initiator = true;
  in.guest = "account:g";
  in.owner = {HopHintOwnerAction::RefuseGuest, ""}; // it offered no other hop
  in.failed_hop_is_ours = true;
  in.same_hop_retry_left = true;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RetrySameHop);
  in.same_hop_retry_left = false;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefuseGuest) << "the retries ran out";
  in.same_hop_retry_left = true;
  in.failed_hop_is_ours = false;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefuseGuest) << "a hop we are not on is not shown to work";

  in.failed_hop_is_ours = true;
  in.owner = {HopHintOwnerAction::RePick, "hop:x"};
  in.already_moved_guest_to_failed_hop = true;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RetrySameHop) << "moved here for it, and the hop works";
  in.already_moved_guest_to_failed_hop = false;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::Repick) << "another hop serves it: the move, not a retry";
  in.may_leave_prefer_local = false;
  EXPECT_EQ(DecideHopFailure(in), HopFailureAction::RefuseGuest) << "our own LAN hop it cannot reach: no retry";
}

// A refusal counts only if it answers where the guest is: the report it names is still open.
TEST(CallHopJoinLogicTest, ARefusalAnswersTheReportItNames) {
  HopRefuseInput in;
  EXPECT_EQ(DecideHopRefuse(in), HopRefuseAction::Leave) << "a refusal at join answers no report";

  in.open_report_id = "r2";
  in.in_reply_to = "r2";
  EXPECT_EQ(DecideHopRefuse(in), HopRefuseAction::Leave) << "it answers the open report";
  in.in_reply_to = "r1";
  EXPECT_EQ(DecideHopRefuse(in), HopRefuseAction::IgnoreStale) << "it answers an earlier report";

  // 2026-12-06: the report was closed by the attach the owner's fan-out began; then its answer came.
  in.open_report_id.clear();
  in.report_superseded = true;
  in.in_reply_to = "r2";
  EXPECT_EQ(DecideHopRefuse(in), HopRefuseAction::IgnoreStale);
  in.in_reply_to.clear();
  EXPECT_EQ(DecideHopRefuse(in), HopRefuseAction::IgnoreStale) << "an older owner's answer to that report";

  in.open_report_id = "r3";
  EXPECT_EQ(DecideHopRefuse(in), HopRefuseAction::Leave) << "an older owner's answer while a report is open";
}

} // namespace
} // namespace pp::calls
