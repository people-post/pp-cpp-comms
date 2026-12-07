#include "calls/CallHopJoinLogic.h"

#include "live/LivePlannerSelectLogic.h"

#include "calls/types/Names.h"

namespace pp::calls {

bool IsHopActiveCall(const HopActiveCallInput& in) {
  if (in.call_id.empty()) {
    return false;
  }
  // SoftMigrate / WaitForAttach are exclusive while in flight (zombie Active disk rows).
  if (!in.flight_call_id.empty()) {
    return in.flight_call_id == in.call_id;
  }
  if (!in.attach_wait_call_id.empty()) {
    return in.attach_wait_call_id == in.call_id;
  }
  // V036: the seat's bind is the media-active answer — never vetoed by a leftover engine call id.
  if (in.seat_bound) {
    if (in.seat_bound_to_call) {
      return true;
    }
    if (!in.seat_bound_call_id.empty()) {
      return false;
    }
  } else if (!in.guest_call_id.empty()) {
    // A guest attach bound without a seat (unit tests): exclusive while its call is still active.
    if (in.guest_call_id == in.call_id) {
      return true;
    }
    if (in.guest_session_active) {
      return false;
    }
  }
  return in.call_session_active;
}

LocalAcceptHopAction DecideLocalAcceptHop(const size_t n_joined, const bool has_invite_hint, const bool group_call) {
  // A group call's invite naming the hop it is on: the call went there and never comes back
  // (V050) — whoever joins it now joins it there, however few are in it (V053: someone waiting
  // alone). A 1:1's hint is stale: a hint never makes 1:1 a group (V025 / V038).
  if (has_invite_hint && (group_call || ShouldArmRelayPlanner(n_joined))) {
    return LocalAcceptHopAction::AttachToInviteHint;
  }
  return ShouldArmRelayPlanner(n_joined) ? LocalAcceptHopAction::JoinGroup : LocalAcceptHopAction::StayDirect;
}

JoinWithoutHintAction DecideJoinWithoutHint(const JoinWithoutHintInput& in) {
  if (in.on_hop_for_call) {
    return JoinWithoutHintAction::AlreadyOnHop;
  }
  if (in.flight_busy_for_call) {
    return JoinWithoutHintAction::KeepFlight;
  }
  return in.may_prefer_local_hop ? JoinWithoutHintAction::PickHop : JoinWithoutHintAction::WaitForAttach;
}

RemoteAcceptHopAction DecideRemoteAcceptHop(const RemoteAcceptHopInput& in) {
  if (!in.active_call) {
    return RemoteAcceptHopAction::IgnoreNotActive;
  }
  // On the hop already: the call stays there whoever joins (V050 monotonic; V053 a rejoin at 2).
  if (in.on_hop_for_call) {
    return RemoteAcceptHopAction::RefreshOnHop;
  }
  if (!ShouldArmRelayPlanner(in.n_joined)) {
    return RemoteAcceptHopAction::StayDirect;
  }
  return in.migrate_in_flight ? RemoteAcceptHopAction::JoinFlight : RemoteAcceptHopAction::ResolveAndMigrate;
}

JoinedCountHopAction DecideJoinedCountHop(const JoinedCountHopInput& in) {
  if (!ShouldArmRelayPlanner(in.n_joined)) {
    return JoinedCountHopAction::None;
  }
  if (in.on_hop_for_call) {
    return JoinedCountHopAction::SyncSubscriptions;
  }
  if (in.migrate_in_flight) {
    return JoinedCountHopAction::SkipInFlight;
  }
  if (in.attach_wait_for_call) {
    return JoinedCountHopAction::SkipAttachWait;
  }
  if (in.has_sfu_hint) {
    return JoinedCountHopAction::None;
  }
  // V050: with a planned hop the initiator forms the group from the joiner's CallAccept — a roster
  // showing the join first (transports reorder) must not migrate without its hop report. Only a
  // joiner this device invited accepts here; one another member added accepts to that member.
  if (in.planned_hop && in.initiator_awaits_own_invitee) {
    return JoinedCountHopAction::AwaitJoinerAccept;
  }
  return JoinedCountHopAction::Migrate;
}

bool ExpectsGroupAttach(const InboundAttachInput& in) {
  if (!in.active_call) {
    return false;
  }
  const bool group = ShouldArmRelayPlanner(in.n_joined);
  // A late accepter tries direct before it knows the group's size; when that fails, the hop's attach
  // still takes it into the call (#380) instead of waiting out the attach wait it would then refuse.
  if (!in.status_allows_hop && !(in.direct_failed && group)) {
    return false;
  }
  return group || in.attach_wait_for_call || in.flight_for_call || in.on_hop;
}

HopFailureAction DecideHopFailure(const HopFailureInput& in) {
  if (!in.sticky_initiator) {
    return HopFailureAction::Ignore; // only the sticky initiator answers hop hints
  }
  if (in.guest.empty()) {
    return HopFailureAction::Ignore;
  }
  // No other hop for the joiner: before refusing it, send it back to ours while that hop works for the group.
  const auto no_shared_hop = [&in]() {
    return in.failed_hop_is_ours && in.same_hop_retry_left ? HopFailureAction::RetrySameHop
                                                           : HopFailureAction::RefuseGuest;
  };
  if (in.already_moved_guest_to_failed_hop) {
    return no_shared_hop(); // V050: one hop change per joiner
  }
  if (in.owner.action == HopHintOwnerAction::RefuseGuest) {
    return no_shared_hop();
  }
  if (!in.may_leave_prefer_local) {
    return HopFailureAction::RefuseGuest;
  }
  if (in.on_pick && !in.owner.preferred_hop_peer_id.empty()) {
    return HopFailureAction::RefanOut;
  }
  return in.migrate_in_flight ? HopFailureAction::Coalesce : HopFailureAction::Repick;
}

HopRefuseAction DecideHopRefuse(const HopRefuseInput& in) {
  if (!in.in_reply_to.empty()) {
    return in.in_reply_to == in.open_report_id ? HopRefuseAction::Leave : HopRefuseAction::IgnoreStale;
  }
  if (in.report_superseded && in.open_report_id.empty()) {
    return HopRefuseAction::IgnoreStale;
  }
  return HopRefuseAction::Leave;
}

} // namespace pp::calls
