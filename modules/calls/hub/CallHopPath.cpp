#include "calls/hub/CallHopPath.h"

#include "calls/CallHopJoinLogic.h"
#include "calls/CallSessionLogic.h"
#include "calls/CallSessionQueries.h"
#include "mesh/types/MediaChannel.h"
#include "live/LivePlannerSelectLogic.h"
#include "live/LivePlannerSelectLogic.h"

#include "live/LiveAdaptation.h"
#include "live/LiveRole.h"
#include "calls/CallHopPlan.h"
#include "calls/CallHopAttachLogic.h"
#include "core/types/Localized.h"
#include "core/people/ContactTypes.h"
#include "core/people/PeerDisplayLabel.h"
#include "common/runtime/AppRuntime.h"
#include "common/LogText.h"
#include "common/Utilities.h" // GenerateUuid: a failure report's id
#include "live/types/MediaSessionsOwner.h"
#include "mesh/types/MeshHopDial.h"
#include "mesh/media_plane/MediaRelayAttach.h"
#include "calls/CallMediaFrameContext.h"
#include "live/transport/LiveRelayAttach.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <variant>
#include <unordered_map>
#include <unordered_set>
#include "calls/types/Names.h"
#include "live/LiveKeyRing.h"
#include "live/LiveMediaClaim.h"
#include "calls/SoftMigrateLogic.h"
#include <functional>

namespace pp::calls {

namespace {

/** An error in calls' own words (the user's language): its text is what the user reads (Error::user). */
Error UserError(const std::string& words) {
  return Error(words).WithUser(words);
}

/** A media error the group path words itself from `key`: the notice shows the sentence as is. */
hop_report::MediaError WordedError(const std::string& call_id, const char* key) {
  const std::string words = Localized(key);
  return hop_report::MediaError{call_id, words, words};
}

} // namespace

CallHopPath::CallHopPath(std::string call_id, const ICallSessionReader& sessions, ICallSessionNotes& notes,
                         const IContactBook& contacts, LiveSession& session, CallHopService& hops,
                         const pp::adp::Clock& clock)
    : keys_(session.Keys()),
      policy_(session.Policy()),
      call_id_(std::move(call_id)),
      sessions_(sessions),
      notes_(notes),
      contacts_(contacts),
      session_(session),
      engine_(session.Engine()),
      hops_(hops),
      relay_deps_(hops.RelayDeps()),
      ranking_(hops.Ranking()),
      planning_(hops.Planning()),
      clock_(clock),
      liveness_(session.Liveness()) {
  redirectLogger("CallHopPath");
  // Who else is in the call is the session's participants (calls' workflow admits them on each roster change).
  LiveRelayPathPorts leg_ports;
  leg_ports.self = [this]() -> std::optional<LiveParticipantId> {
    auto local = host_.local_account_identity ? host_.local_account_identity() : Roe<std::string>(Error("unbound"));
    return local ? std::optional<LiveParticipantId>(*local) : std::nullopt;
  };
  // Who is in is the session's; whether calls can vouch for it now is a read of its rows (an unreadable store pauses
  // the clocks, V067).
  leg_ports.people_known = [this]() { return static_cast<bool>(sessions_.ListParticipants(call_id_)); };
  leg_ports.video_channel = mesh::VideoChannel(mesh::kDefaultVideoLevel); // calls send one video level, the default
  path_.SetPorts(std::move(leg_ports));
  path_.SetHost(this);
}

void CallHopPath::SetHostPorts(HostPorts ports) {
  host_ = std::move(ports);
  // Live's signals ride the same lane: calls' wire for them (CallLiveSignals), sent through these ports.
  signals_.SetPorts(CallLiveSignalsPorts{host_.local_account_identity, host_.fan_out_joined, host_.send_direct});
}

CallHopPath::~CallHopPath() {
  // No RemoveClientTransportLostObserver here: the relay may already be gone (CallStack::Shutdown
  // clears the media plane first; mesh stop unwatches through UnwatchRelay before the deps change).
  // Invalidating drops notices still queued for us.
  session_.CloseRelayPath(); // it holds what this path lent it (the signals, the relay deps)
}

LiveRelayPath& CallHopPath::OpenRelayPath() {
  LiveRelayPathSpec spec;
  spec.frame_context = CallMediaSfuContext(call_id_);
  spec.send = hops_.RelayPort();
  spec.seat_ports = [this]() { return relay_deps_.AttachPorts(); };
  spec.signals = &signals_;
  spec.clock = &clock_;
  LiveRelayPath& path = session_.OpenRelayPath(std::move(spec));
  channel_ = session_.FrameChannel();
  return path;
}

void CallHopPath::OnRelayDepsChanged() {
  channel_->SetSendPort(hops_.RelayPort()); // the old client's port closed with the swap: frames go to the new one
  Seat().UnwatchLoss();                     // no-op after UnwatchRelay (the deps' owner unwatches before it swaps them)
  Seat().WatchLoss();
  // The deps changed under a live hop call (a mesh stop and start): the old client's session went while we were not
  // watching, so its loss never reached us. A client with no session now is a lost session: reattach as for one (the
  // same attempts, backoff and give-up). A client still attached (the same client, its session kept) is left alone.
  if (relay_deps_.relay && !relay_deps_.relay->IsAttached()) {
    path_.OnSeatLost();
  }
}

void CallHopPath::UnwatchRelay() {
  Seat().UnwatchLoss();
}

void CallHopPath::SetMediaKeyStore(ICallMediaKeyStore* keys) {
  media_keys_ = keys;
}

void CallHopPath::SetSeatPorts(CallHopPathSeatPorts ports) {
  seat_.Set(std::move(ports));
}

void CallHopPath::SetHopArmingPorts(CallHopArmingPorts ports) {
  arming_.Set(std::move(ports));
}

bool CallHopPath::IsAwaitingSfuRecovery() const {
  return path_.InFlight() || path_.AttachWaiting() || path_.AttemptInFlight();
}

bool CallHopPath::IsSfuAttached() const {
  return path_.Seated();
}

bool CallHopPath::IsOnSfuForCall(const std::string& call_id) const {
  return call_id == call_id_ && path_.LiveOnSeat();
}

bool CallHopPath::IsSoftMigrateInFlight() const {
  return path_.InFlight();
}

CallRecovery CallHopPath::Recovery() const {
  if (path_.InFlight()) {
    return CallRecovery::Migrating;
  }
  if (path_.AttachWaiting()) {
    return CallRecovery::WaitingForHop;
  }
  if (path_.AttemptInFlight()) {
    return CallRecovery::Reattaching;
  }
  // From the first reattach attempt until one succeeds (attempts reset): between attempts and after
  // they ran out too, nothing flows.
  if (path_.Attempts() > 0) {
    return CallRecovery::HopLost;
  }
  return CallRecovery::None;
}

bool CallHopPath::IsSfuAttachWaitActive() const {
  return path_.AttachWaiting();
}

void CallHopPath::BeginSfuAttachWait(const std::string& call_id) {
  if (!ForThisCall(call_id, "BeginSfuAttachWait")) {
    return;
  }
  path_.BeginAttachWait(); // the policy's wait (calls: kSfuAttachWaitDefaultMs)
}

void CallHopPath::ClearSfuAttachWait() {
  path_.ClearAttachWait();
}

void CallHopPath::OnAttachWaitTimerFire() {
  if (!path_.AttachWaiting()) {
    return;
  }
  if (path_.Seated()) {
    ClearSfuAttachWait();
    return;
  }
  StepPath(LivePathEvent::RelayGaveUp, call_id_);
  // Attach-wait expiry runs PollPendingSfuAttach for eject / recovery (timer primary path).
  PollPendingSfuAttach();
}

CallHopPath::HopFacts CallHopPath::HopFactsFor(const std::string& call_id) const {
  size_t n_joined = 0;
  bool has_hint = false;
  if (!call_id.empty()) {
    if (auto j = sessions_.CountJoined(call_id)) {
      n_joined = *j;
    }
    if (auto session = sessions_.LoadSession(call_id);
        session && session->has_value() && (*session)->sfu_hint && !(*session)->sfu_hint->empty()) {
      has_hint = true;
    }
  }
  const auto arming_ports = arming_.Get();
  HopFacts facts;
  facts.allows_relay_path = !arming_ports->IsBound() || arming_ports->hop_ops_allowed();
  facts.should_arm_relay = ShouldArmRelayPlanner(n_joined);
  facts.has_relay_hint = has_hint;
  facts.relay_attached = path_.Seated() && engine_->Runs();
  return facts;
}

void CallHopPath::SetReports(OwnerOutbox<HopReport> reports) {
  reports_ = std::move(reports);
}

void CallHopPath::StepPath(const LivePathEvent event, const std::string& call_id, const bool report_keep) {
  LivePathFacts facts;
  facts.by = LivePathKind::RelaySeat;
  facts.media_live = path_.Seated() && engine_->Runs();
  const LiveSessionPath prev = session_.Path();
  const LivePathStep step = session_.StepPath(event, facts);
  const LiveSessionPath& now = session_.Path();
  if (step.decision == LivePathDecision::Ignore) {
    log().info << "path ignore event=" << LivePathEventName(event) << " state=" << LivePathStateName(prev.state)
               << " call_id=" << pp::logging::LogId(call_id);
    return;
  }
  if (step.decision == LivePathDecision::Transition) {
    log().info << "path=" << LivePathStateName(prev.state) << "/" << LivePathTakeName(prev.take) << "->"
               << LivePathStateName(now.state) << "/" << LivePathWhyName(now.why) << "/" << LivePathTakeName(now.take)
               << " event=" << LivePathEventName(event) << " call_id=" << pp::logging::LogId(call_id)
               << " migrate_gen=" << path_.Generation();
  } else {
    log().info << "path keep state=" << LivePathStateName(prev.state) << " event=" << LivePathEventName(event)
               << " call_id=" << pp::logging::LogId(call_id);
  }
  if (step.supersedes_pair) {
    // LS009 change 7: the take supersedes the pair's connect in progress; the pair lets go (its late completions are
    // past the epoch the release moves).
    log().info << "the relay's take supersedes the connecting pair call_id=" << pp::logging::LogId(call_id);
    ReleaseDirectFor(call_id.empty() ? call_id_ : call_id);
  }
  // The call's media status follows the path's steps the relay takes: reported here and only here.
  if (step.decision == LivePathDecision::Transition || report_keep) {
    reports_.Emit(hop_report::Progress{call_id.empty() ? call_id_ : call_id, now});
  }
  if (event == LivePathEvent::Stop) {
    path_.CancelAttachWaitTimer();
  }
}

void CallHopPath::StepMove(const std::string& call_id) {
  // A move is the relay's to make once the group arms it, the product lets the relay act, or the relay is in play.
  const HopFacts facts = HopFactsFor(call_id);
  const LiveSessionPath& path = session_.Path();
  if (!(facts.should_arm_relay || facts.allows_relay_path || path.RelayInPlay())) {
    log().info << "path ignore event=RelayMove (no group yet, the relay not armed) call_id="
               << pp::logging::LogId(call_id);
    return;
  }
  StepPath(LivePathEvent::RelayMove, call_id);
}

void CallHopPath::OnMediaStopped(const std::string& call_id) {
  if (!ForThisCall(call_id, "OnMediaStopped")) {
    return;
  }
  // Invalidate in-flight SoftMigrate / AttachLocalToSfu so they cannot StartDuplex after Leave
  // (Linux quit dogfood: double-free from SDL reopen during teardown).
  StepPath(LivePathEvent::Stop, call_id);
  ++seat_lost_armed_; // no owner to take as gone after a stop
  outbox_.Cancel(seat_lost_timer_);
  outbox_.Cancel(probe_timer_);
  path_.CancelFlights();
  session_.StopRelayPath(); // the seat, the flights, the streams, the liveness watch, the recovery: live's to let go
  path_.ClearNext();
  inbound_gate_.last_failed = false;
  inbound_gate_.last_fail_hop.clear();
  inbound_gate_.open_report_id.clear();
  inbound_gate_.report_superseded = false;
  reports_.Emit(hop_report::Activity{call_id_, {}});
  hop_hint_repicked_.clear();
  same_hop_retries_.clear();
  planning_.Forget(call_id);
  if (path_.AttachWaiting() && call_id == call_id_) {
    ClearSfuAttachWait();
  }
}

void CallHopPath::PollPendingSfuAttach() {
  const std::string call_id = path_.AttachWaiting() ? call_id_ : std::string{};
  SfuAttachWaitPollInput in;
  in.wait_active = !call_id.empty();
  in.now_ms = clock_.NowMs();
  in.deadline_ms = path_.AttachWaitDeadlineMs();
  in.soft_migrate_in_flight = path_.InFlight();
  in.sfu_attached_for_call = IsOnSfuForCall(call_id);
  if (auto joined = sessions_.CountJoined(call_id)) {
    in.joined_count = *joined;
  }
  in.media_active_mesh_for_call = engine_->RunsOn(LivePathKind::Pair); // the 1:1 still carries this call

  switch (PollSfuAttachWait(in)) {
    case SfuAttachWaitPollResult::Idle:
    case SfuAttachWaitPollResult::Waiting:
      return;
    case SfuAttachWaitPollResult::ClearAttached:
    case SfuAttachWaitPollResult::ClearAsP2p:
      ClearSfuAttachWait();
      return;
    case SfuAttachWaitPollResult::TimeoutLeave:
      ClearSfuAttachWait();
      reports_.Emit(WordedError(call_id_, "call.error.no_media_relay_hop"));
      log().warning << "SFU attach wait timed out call_id=" << pp::logging::LogId(call_id);
      reports_.Emit(hop_report::LeaveWanted{call_id});
      return;
  }
}

void CallHopPath::EjectParticipantAfterMigrateFailure(const std::string& call_id, const std::string& identity,
                                                      const std::string& reason, const std::string& user) {
  if (identity.empty()) {
    return;
  }
  reports_.Emit(hop_report::MediaError{call_id_, reason, user});
  log().warning << "Ejecting " << pp::logging::LogId(identity) << " after soft-migrate failure: " << reason;

  CallLeaveDetail leave;
  leave.call_id = call_id;
  leave.identity = identity;
  auto detail = CallControlCodec::EncodeLeave(leave);
  if (detail) {
    (void)host_.send_direct(identity, CallControlType::CallLeave, *detail, "Left the call");
  }

  notes_.NoteParticipantLeft(call_id, identity);
  OnParticipantGone(call_id, identity);

  if (detail) {
    auto local = host_.local_account_identity();
    if (local) {
      (void)host_.fan_out_joined(call_id, CallControlType::CallLeave, *detail, "Left the call", *local);
    }
  }
  reports_.Emit(hop_report::Changed{call_id_});
}

uint32_t CallHopPath::PublisherStreamIdForLocal() const {
  auto local = host_.local_account_identity();
  if (!local) {
    return 1;
  }
  return session_.StreamIdOf(*local); // the call's session's (LS007: calls never hash an identity)
}

void CallHopPath::RefreshAdaptation(const std::string& call_id) {
  // The user's switch: adaptation never turns the camera off (it pauses the video send), so this reads it as set.
  RefreshAdaptation(call_id, engine_->IsCameraEnabled());
}

void CallHopPath::RefreshAdaptation(const std::string& call_id, bool camera_user_wants) {
  if (!ForThisCall(call_id, "RefreshAdaptation")) {
    return;
  }
  bool video_allowed = false;
  if (auto session = sessions_.LoadSession(call_id); session && session->has_value()) {
    video_allowed = (*session)->video_allowed;
  }
  path_.RefreshAdaptation(camera_user_wants, video_allowed); // the call's video leave is calls'; the mechanism live's
}

LiveRelayHealth CallHopPath::HopHealth() const {
  if (!relay_deps_.relay || !path_.Seated()) {
    return {};
  }
  // The relay's session health, in the call's terms (Call details, media health).
  const mesh::MediaRelayClientHealth relay = relay_deps_.relay->HealthSnapshot();
  LiveRelayHealth hop;
  hop.attached = relay.attached;
  hop.link = LiveLinkCounters{.available = relay.link_available,
                              .link_id = relay.link_id,
                              .reliable_sent = relay.reliable_sent,
                              .retransmits = relay.retransmits,
                              .srtt_ms = relay.srtt_ms};
  hop.unopened_frames = channel_->UnopenedFrames();
  return hop;
}

void CallHopPath::OnParticipantGone(const std::string& call_id, const std::string& identity) {
  if (!ForThisCall(call_id, "OnParticipantGone")) {
    return;
  }
  if (!path_.DropParticipant(identity)) {
    return; // never our own publisher
  }
  reports_.Emit(hop_report::Changed{call_id_});
}

void CallHopPath::HandleLiveEvent(const LiveEvent& event) {
  std::visit([this](const auto& e) { OnLiveEvent(e); }, event);
}

void CallHopPath::OnLivenessDue(const live_relay_path_event::LivenessDue& due) {
  // Our side carries the call: on the hop, nothing being moved or recovered (else every clock pauses).
  const bool our_media_live = path_.Seated() && engine_->Runs() && Recovery() == CallRecovery::None;
  if (!path_.OnLivenessDue(due, our_media_live)) {
    return; // a stale step
  }
  // Re-judged every tick, not only at an attach, a quote or a camera switch: a pause decided on a passing reading (the
  // path's pressure while the call moved to the hop) would otherwise hold for the rest of the call. What the step found
  // comes after, as the session's events (OnLiveEvent).
  RefreshAdaptation(call_id_);
}

void CallHopPath::OnLiveEvent(const live_event::Left& left) {
  if (left.why == LiveLeftWhy::Gone) {
    reports_.Emit(hop_report::ParticipantLost{call_id_, left.who}); // V067: nothing from them for the gone window
  } else {
    OnParticipantGone(call_id_, left.who); // out of the call some other way (a roster, a removal): their stream goes
  }
}

void CallHopPath::OnLiveEvent(const live_event::Heard& heard) {
  auto rows = sessions_.ListParticipants(call_id_);
  if (!rows) {
    return; // heard again at the next change of who is in
  }
  for (const CallParticipant& row : *rows) {
    if (row.state == CallParticipantState::Joined || session_.StreamIdOf(row.identity) != heard.stream_id) {
      continue;
    }
    if (row.state == CallParticipantState::Left || row.state == CallParticipantState::Removed) {
      // MC005: a Left stands, so what is heard follows what is shown: their stream goes.
      log().info << "stream of a participant who left dropped who=" << pp::logging::LogId(row.identity)
                 << " call_id=" << pp::logging::LogId(call_id_);
      OnParticipantGone(call_id_, row.identity);
    } else {
      reports_.Emit(hop_report::PublisherHeard{call_id_, row.identity}); // MC003 5: their frames are their join
    }
    return;
  }
}

void CallHopPath::OnLiveEvent(const live_event::Quiet& /*quiet*/) {
  reports_.Emit(hop_report::Changed{call_id_}); // their tiles read "Reconnecting…" (the session view)
}

void CallHopPath::OnLiveEvent(const live_event::CutOff& cut_off) {
  if (cut_off.on) {
    // V067 8: the call went quiet for us, not one of them for everyone — the call reconnects, nobody is dimmed.
    reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.reconnecting")});
    StepPath(LivePathEvent::NeverHeard, call_id_, /*report_keep=*/true);
  } else if (cut_off.carrying) {
    reports_.Emit(hop_report::Activity{call_id_, {}});
    StepPath(LivePathEvent::Seated, call_id_, /*report_keep=*/true);
  } // else our own recovery owns the line now
  reports_.Emit(hop_report::Changed{call_id_});
}

void CallHopPath::OnLiveEvent(const live_event::TakenAsGone& /*taken*/) {
  reports_.Emit(hop_report::RejoinWanted{call_id_});
}

void CallHopPath::OnLiveEvent(const live_event::GaveUp& gave_up) {
  // Calls' words for live's codes: asleep past the others' wait (V067 6), shut out and not let back in (V067 8).
  const char* key = gave_up.code == LiveErrorCode::AwayTooLong ? "call.error.away_too_long" : "call.error.cut_off";
  log().warning << "leaving: " << LiveErrorCodeName(gave_up.code) << " call_id=" << pp::logging::LogId(call_id_);
  {
    const std::string words = Localized(key);
    reports_.Emit(hop_report::MediaError{call_id_, words, words});
  }
  reports_.Emit(hop_report::LeaveWanted{call_id_});
}

bool CallHopPath::SettleFinishedMigrate(const std::string& call_id) {
  path_.ReleaseFlight();
  if (!(path_.Seated() && engine_->Runs())) {
    return false;
  }
  ClearSfuAttachWait();
  SyncSfuSubscriptions(call_id);
  path_.ClearNext(LiveRelayPath::NextTake::Kind::Attach);
  reports_.Emit(hop_report::Changed{call_id_});
  return true;
}

std::vector<std::string> CallHopPath::JoinedRemoteIdentities(const std::string& call_id,
                                                             const std::string& local_identity) const {
  return call_queries::JoinedRemoteIdentities(sessions_, call_id, local_identity);
}

std::vector<std::string> CallHopPath::JoinedMembersOtherThan(const std::string& call_id,
                                                             const std::string& guest) const {
  auto local = host_.local_account_identity();
  std::vector<std::string> out;
  for (std::string& identity : JoinedRemoteIdentities(call_id, local ? *local : std::string())) {
    if (identity != guest) {
      out.push_back(std::move(identity));
    }
  }
  return out;
}

bool CallHopPath::ResolveGroupHopForJoin(const std::string& call_id, const std::string& joiner_identity) {
  auto local = host_.local_account_identity();
  if (!local || !IsStickyInitiator(call_id, *local)) {
    // LS009 change 5: the join is the owner's to decide (its pick, and the joiner's failure reports to it). A member
    // that invited them neither adjusts the plan nor refuses them.
    return true;
  }
  const auto outcome = planning_.ResolveAtJoin(call_id, joiner_identity,
                                               JoinedRemoteIdentities(call_id, local ? *local : std::string()));
  if (outcome.adjusted_plan) {
    notes_.NotePlannedHop(call_id, *outcome.adjusted_plan);
  }
  if (outcome.action == CallHopPlanning::JoinOutcome::Action::RefuseJoiner) {
    RefuseGuestNoSharedHop(call_id, joiner_identity);
    return false;
  }
  return true;
}

bool CallHopPath::AwaitsOwnInviteeAccept(const std::string& call_id, const std::string& local_identity) const {
  return call_queries::AwaitsOwnInviteeAccept(sessions_, call_id, local_identity);
}

CallHopScope CallHopPath::InferScopeForCall(const std::string& call_id, const std::string& local_identity) const {
  return ranking_.ScopeForPeers(JoinedRemoteIdentities(call_id, local_identity));
}

bool CallHopPath::LanReachabilityConfirmedForCall(const std::string& call_id, const std::string& local_identity) const {
  return ranking_.LanConfirmedForPeers(JoinedRemoteIdentities(call_id, local_identity));
}

bool CallHopPath::IsActiveCallForTopology(const std::string& call_id) const {
  const auto seat_ports = seat_.Get();
  auto session_active = [this](const std::string& id) -> bool {
    if (id.empty()) {
      return false;
    }
    if (auto active = sessions_.ListActiveSessions(); active) {
      for (const CallSession& session : *active) {
        if (session.call_id == id) {
          return true;
        }
      }
    }
    return false;
  };
  HopActiveCallInput in;
  in.call_id = call_id;
  in.flight_call_id = path_.InFlight() ? call_id_ : std::string{};
  in.attach_wait_call_id = path_.AttachWaiting() ? call_id_ : std::string{};
  in.seat_bound = seat_ports->IsBound();
  if (in.seat_bound) {
    in.seat_bound_to_call = seat_ports->is_bound(call_id);
    in.seat_bound_call_id = seat_ports->bound_call_id();
  } else {
    in.guest_call_id = path_.OnRemoteSeat() ? call_id_ : std::string{};
    in.guest_session_active = session_active(path_.OnRemoteSeat() ? call_id_ : std::string{});
  }
  in.call_session_active = session_active(call_id);
  return IsHopActiveCall(in);
}

void CallHopPath::FanOutSfuAttachForHop(const std::string& call_id, const std::string& hop_peer_id) {
  if (hop_peer_id.empty()) {
    return;
  }
  signals_.Send(call_id, {},
                LiveSeatNotice{hop_peer_id, ranking_.HopMultiaddr(hop_peer_id), PublisherStreamIdForLocal()});
  if (hop_peer_id == group_relay_.relay) {
    TellGroupRelay(call_id, {}); // the group's relay again, by its number (no move)
  }
}

void CallHopPath::RunHeldMove(const std::string& call_id, const std::string& prefer) {
  if (!path_.AttachedRelay().empty() && prefer == path_.AttachedRelay()) {
    FanOutSfuAttachForHop(call_id, prefer);
    SyncSfuSubscriptions(call_id);
    return;
  }
  if (path_.InFlight()) {
    HoldMove(prefer);
    return;
  }
  log().info << "Flush pending hop prefer=" << pp::logging::LogId(prefer) << " call_id=" << pp::logging::LogId(call_id);
  const LiveRelayPath::Take take = path_.BeginTake();
  MaybeSoftMigrateToSfuAsync(call_id, SoftMigrateTrigger::IceRecover, prefer, take.gen,
                             [this, call_id, take](Roe<void> /*mig*/) {
                               Defer([this, call_id, take]() {
                                 if (!path_.EndTake(take)) {
                                   return; // superseded
                                 }
                                 FlushNextTake();
                                 reports_.Emit(hop_report::Changed{call_id_});
                               });
                             });
}

void CallHopPath::NoteRemotePublisherFromAttach(const CallSfuAttachDetail& attach) {
  // A seat notice, decoded: the relay leg notes the publisher's stream (and subscribes it on the hop).
  path_.OnSignal(LiveSeatNotice{attach.hop_peer_id, attach.hop_multiaddr, attach.publisher_stream_id}, path_.Seated());
}

void CallHopPath::SyncSfuSubscriptions(const std::string& /*call_id*/) {
  path_.SyncSubscriptions(path_.Seated());
}

bool CallHopPath::MigrateFlightBusyFor(const std::string& call_id) const {
  return path_.InFlight() && call_id == call_id_;
}

bool CallHopPath::ExpectsGroupMedia(const std::string& call_id) const {
  if (call_id.empty() || call_id != call_id_) {
    return false;
  }
  LiveExpectGroupRelayInput in;
  in.awaiting_relay_recovery = IsAwaitingSfuRecovery();
  in.relay_attached = IsSfuAttached();
  if (auto n = sessions_.CountJoined(call_id)) {
    in.joined_count = *n;
  }
  if (auto session = sessions_.LoadSession(call_id);
      session && *session && (*session)->sfu_hint && !(*session)->sfu_hint->empty()) {
    in.has_relay_hint = true;
  }
  return ShouldExpectGroupRelayMigration(in);
}

bool CallHopPath::OnLocalAcceptJoined(const std::string& call_id, size_t n_joined,
                                      const std::optional<std::string>& sfu_hint) {
  if (!ForThisCall(call_id, "OnLocalAcceptJoined")) {
    return false;
  }
  if (const HopFacts facts = HopFactsFor(call_id); facts.should_arm_relay || facts.has_relay_hint) {
    StepPath(facts.has_relay_hint ? LivePathEvent::RelayAttach : LivePathEvent::RelayWait, call_id);
  }
  bool group_call = false;
  if (auto session = sessions_.LoadSession(call_id); session && session->has_value()) {
    auto offered = sessions_.ListParticipants(call_id);
    group_call = CallSessionLogic::IsGroupCall(**session, offered ? offered->size() : 0);
  }
  switch (DecideLocalAcceptHop(n_joined, sfu_hint && !sfu_hint->empty(), group_call)) {
    case LocalAcceptHopAction::AttachToInviteHint:
      AttachFromInviteHint(call_id, *sfu_hint);
      return true;
    case LocalAcceptHopAction::JoinGroup:
      JoinGroupWithoutHint(call_id, n_joined);
      return true;
    case LocalAcceptHopAction::StayDirect:
      break;
  }
  StayDirectAfterAccept(call_id, n_joined);
  return false;
}

void CallHopPath::AttachFromInviteHint(const std::string& call_id, const std::string& hop_peer_id) {
  StepPath(LivePathEvent::RelayAttach, call_id, /*report_keep=*/true);
  CallSfuAttachDetail attach;
  attach.call_id = call_id;
  attach.hop_peer_id = hop_peer_id;
  attach.hop_multiaddr = ranking_.HopMultiaddr(hop_peer_id);
  attach.publisher_stream_id = PublisherStreamIdForLocal();
  reports_.Emit(hop_report::MediaAttempted{call_id});
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.connecting_media_relay")});
  reports_.Emit(hop_report::Changed{call_id_});
  if (MigrateFlightBusyFor(call_id)) {
    // Inbound CallSfuAttach already dialing — do not bump the flight generation.
    log().info << "OnLocalAcceptJoined keep in-flight attach (invite hint) call_id=" << pp::logging::LogId(call_id);
    DeferInboundSfuAttach(call_id, attach);
    return;
  }
  const LiveRelayPath::Take take = path_.BeginTake();
  AttachLocalToSfuAsync(call_id, attach, [this, call_id, take](Roe<void> ok) {
    Defer([this, call_id, ok, take]() { FinishInviteHintAttach(call_id, take, ok); });
  });
}

void CallHopPath::FinishInviteHintAttach(const std::string& call_id, const LiveRelayPath::Take& take,
                                         const Roe<void>& ok) {
  if (!path_.EndTake(take)) {
    return; // superseded
  }
  if (!ok) {
    if (path_.Seated() && engine_->Runs()) {
      SyncSfuSubscriptions(call_id);
      reports_.Emit(hop_report::Changed{call_id_});
      return;
    }
    log().warning << "AttachLocalToSfu (invite hint) failed: " << ok.error().message;
    reports_.Emit(hop_report::MediaError{call_id_, ok.error().message, ok.error().user});
    // V050: a joiner the group's hop cannot serve asks the owner (one hop change per joiner, or a
    // refusal) — ReportSfuAttachFailedToInitiator leaves when we are the owner ourselves.
    std::string hop;
    if (auto session = sessions_.LoadSession(call_id); session && session->has_value() && (*session)->sfu_hint) {
      hop = *(*session)->sfu_hint;
    }
    ReportSfuAttachFailedToInitiator(call_id, hop, ok.error().message);
  } else {
    path_.ClearNext(LiveRelayPath::NextTake::Kind::Attach);
  }
  FlushNextTake();
  reports_.Emit(hop_report::Changed{call_id_});
}

void CallHopPath::JoinGroupWithoutHint(const std::string& call_id, size_t n_joined) {
  reports_.Emit(hop_report::MediaAttempted{call_id});
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.setting_up_group")});
  reports_.Emit(hop_report::Changed{call_id_});
  JoinWithoutHintInput in;
  in.on_hop_for_call = IsOnSfuForCall(call_id);
  in.flight_busy_for_call = MigrateFlightBusyFor(call_id);
  switch (DecideJoinWithoutHint(in)) {
    case JoinWithoutHintAction::AlreadyOnHop:
      ClearSfuAttachWait();
      SyncSfuSubscriptions(call_id);
      StepPath(LivePathEvent::Seated, call_id);
      return;
    case JoinWithoutHintAction::KeepFlight:
      // Dogfood: CallSfuAttach often starts AcceptAndAttach before AcceptInvite finishes; bumping
      // the migrate generation would abort that worker before StartDuplex (guest stuck Connecting).
      log().info << "OnLocalAcceptJoined keep in-flight SoftMigrate/attach call_id=" << pp::logging::LogId(call_id);
      StepPath(LivePathEvent::RelayAttach, call_id, /*report_keep=*/true);
      return;
    case JoinWithoutHintAction::WaitForAttach:
      // Must not bump the generation or hold the flight (it defers the inbound attach).
      log().info << "OnLocalAcceptJoined WaitForAttach call_id=" << pp::logging::LogId(call_id) << " n=" << n_joined;
      StepPath(LivePathEvent::RelayWait, call_id, /*report_keep=*/true);
      FlushNextTake();
      return;
  }
}

void CallHopPath::StayDirectAfterAccept(const std::string& call_id, size_t n_joined) {
  ClearSfuAttachWait();
  // Cancel any leftover SoftMigrate / inbound AcceptAndAttach so it cannot StartDuplex on this 1:1
  // after ScheduleStartDirectMedia (dogfood: stale gen StartDuplex → brief hop audio → "direct").
  path_.CancelFlights();
  path_.ReleaseFlight();
  path_.SetAttachingRelay({});
  path_.ClearNext(LiveRelayPath::NextTake::Kind::Attach);
  reports_.Emit(hop_report::Activity{call_id_, {}});
  log().info << "OnLocalAcceptJoined → P2P ScheduleStart call_id=" << pp::logging::LogId(call_id) << " n=" << n_joined;
}

bool CallHopPath::OnRemoteAcceptJoined(const std::string& call_id, size_t n_joined,
                                       const std::string& joiner_identity) {
  if (!ForThisCall(call_id, "OnRemoteAcceptJoined")) {
    return true; // not this path's call: no 1:1 start either (as for a call no longer active)
  }
  RemoteAcceptHopInput in;
  in.active_call = IsActiveCallForTopology(call_id);
  in.n_joined = n_joined;
  in.on_hop_for_call = IsOnSfuForCall(call_id);
  in.migrate_in_flight = path_.InFlight();
  const RemoteAcceptHopAction action = DecideRemoteAcceptHop(in);
  switch (action) {
    case RemoteAcceptHopAction::IgnoreNotActive:
      log().info << "OnRemoteAcceptJoined ignored (not active call) call_id=" << pp::logging::LogId(call_id)
                 << " joiner=" << pp::logging::LogId(joiner_identity)
                 << " media_active=" << pp::logging::LogId(engine_->RunningSessionForLog());
      return true; // the caller must not start direct media for a stale / zombie call
    case RemoteAcceptHopAction::StayDirect:
      log().info << "OnRemoteAcceptJoined stay P2P call_id=" << pp::logging::LogId(call_id) << " n=" << n_joined
                 << " joiner=" << pp::logging::LogId(joiner_identity);
      ClearSfuAttachWait();
      reports_.Emit(hop_report::Activity{call_id_, {}});
      return false;
    case RemoteAcceptHopAction::RefreshOnHop:
      // 2nd concurrent accept: re-fan-out the attach so a joiner that missed the SoftMigrate fan-out
      // while still Ringing can WaitForAttach → attach.
      SyncSfuSubscriptions(call_id);
      RefanOutHopForJoiner(call_id, joiner_identity);
      ClearSfuAttachWait();
      reports_.Emit(hop_report::Changed{call_id_});
      return true;
    case RemoteAcceptHopAction::JoinFlight:
    case RemoteAcceptHopAction::ResolveAndMigrate:
      break;
  }
  log().info << "OnRemoteAcceptJoined call_id=" << pp::logging::LogId(call_id) << " n=" << n_joined
             << " joiner=" << pp::logging::LogId(joiner_identity) << " inflight=" << (path_.InFlight() ? 1 : 0);
  // V050: the first migrate goes to the planned hop — or the one adjustment, or the joiner is
  // refused and the call stays as it is.
  if (action == RemoteAcceptHopAction::ResolveAndMigrate && !ResolveGroupHopForJoin(call_id, joiner_identity)) {
    return true; // joiner refused; nothing to schedule for it
  }
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.setting_up_group")});
  reports_.Emit(hop_report::Changed{call_id_});
  if (action == RemoteAcceptHopAction::JoinFlight) {
    // Overlapping Accept: keep the in-flight SoftMigrate; bumping gen would Detach mid-attach.
    log().info << "OnRemoteAcceptJoined defer SoftMigrate (already in flight) joiner="
               << pp::logging::LogId(joiner_identity);
    return true;
  }
  reports_.Emit(hop_report::MediaAttempted{call_id});
  StepMove(call_id);
  const LiveRelayPath::Take take = path_.BeginTake();
  MaybeSoftMigrateToSfuAsync(call_id, SoftMigrateTrigger::RemoteAcceptObserved, {}, take.gen,
                             [this, call_id, joiner_identity, take](Roe<void> mig) {
                               Defer([this, call_id, joiner_identity, mig, take]() {
                                 FinishRemoteAcceptMigrate(call_id, joiner_identity, take, mig);
                               });
                             });
  return true;
}

void CallHopPath::RefanOutHopForJoiner(const std::string& call_id, const std::string& joiner_identity) {
  if (!relay_deps_.relay) {
    return;
  }
  if (!relay_deps_.relay->IsLocalHopAttached()) {
    // On a remote hop the call's owner tells the joiner where the group is. Without it someone who
    // answered after the SoftMigrate fan-out was told nothing, waited out the attach wait and left with
    // no_media_relay_hop while the others saw one fewer (lab: group_fourth_answers_late). One sender.
    auto local = host_.local_account_identity();
    if (!local || !path_.Seated() || !path_.RemoteSeat() || !(path_.OnRemoteSeat() && call_id == call_id_) ||
        !IsStickyInitiator(call_id, *local)) {
      return;
    }
    log().info << "OnRemoteAcceptJoined re-fan-out CallSfuAttach (remote hop) joiner="
               << pp::logging::LogId(joiner_identity);
    path_.AnnounceSeat(*path_.RemoteSeat());
    TellGroupRelay(call_id, joiner_identity);
    return;
  }
  auto hop = relay_deps_.relay->LocalPeerIdBase58();
  auto local = host_.local_account_identity();
  if (!hop || !local) {
    return;
  }
  log().info << "OnRemoteAcceptJoined re-fan-out CallSfuAttach joiner=" << pp::logging::LogId(joiner_identity);
  signals_.Send(call_id, {}, LiveSeatNotice{*hop, ranking_.HopMultiaddr(*hop), PublisherStreamIdForLocal()});
  TellGroupRelay(call_id, joiner_identity);
}

void CallHopPath::FinishRemoteAcceptMigrate(const std::string& call_id, const std::string& joiner_identity,
                                            const LiveRelayPath::Take& take, const Roe<void>& mig) {
  if (!path_.EndTake(take)) {
    return; // superseded
  }
  if (SettleFinishedMigrate(call_id)) {
    return;
  }
  auto local = host_.local_account_identity();
  if (!mig && (!local || !IsStickyInitiator(call_id, *local))) {
    // LS009 change 5: not the owner: the joiner is not ours to eject; the owner's pick or its failure report decides.
    log().warning << "MaybeSoftMigrateToSfu failed (not the owner: the joiner stays): " << mig.error().message;
  } else if (!mig) {
    log().warning << "MaybeSoftMigrateToSfu failed: " << mig.error().message;
    if (mig.error().message.empty()) {
      const std::string words = Localized("call.error.no_media_relay_hop");
      EjectParticipantAfterMigrateFailure(call_id, joiner_identity, words, words);
    } else {
      EjectParticipantAfterMigrateFailure(call_id, joiner_identity, mig.error().message, mig.error().user);
    }
  }
  // Non-initiator WaitForAttach: keep wait; apply deferred CallSfuAttach from owner.
  FlushNextTake();
  reports_.Emit(hop_report::Changed{call_id_});
}

void CallHopPath::OnPeerMediaRelayCapLearned(const std::string& call_id, const std::string& peer_id) {
  if (call_id.empty() || !ForThisCall(call_id, "OnPeerMediaRelayCapLearned")) {
    return;
  }
  size_t n_joined = 0;
  if (auto joined = sessions_.CountJoined(call_id)) {
    n_joined = *joined;
  }
  LiveRelayCapNudgeInput in;
  in.media_relay_newly_true = true;
  in.joined_count = n_joined;
  in.relay_attach_wait_active = IsSfuAttachWaitActive();
  in.relay_attached = IsSfuAttached();
  in.already_on_relay_for_session = IsOnSfuForCall(call_id);
  if (!ShouldNudgeSoftMigrateOnRelayCap(in)) {
    log().info << "SoftMigrate relay-cap nudge skipped (1:1 stay Direct) call_id=" << pp::logging::LogId(call_id)
               << " n=" << in.joined_count << " peer=" << pp::logging::LogId(peer_id);
    return;
  }
  StepMove(call_id);
  MaybeSoftMigrateToSfuAsync(call_id, SoftMigrateTrigger::JoinedCountObserved, {}, 0, [this](Roe<void> mig) {
    if (!mig) {
      log().warning << "SoftMigrate (relay-cap nudge) failed: " << mig.error().message;
    }
    Defer([this]() { reports_.Emit(hop_report::Changed{call_id_}); });
  });
}

void CallHopPath::OnJoinedCountObserved(const std::string& call_id, size_t n_joined) {
  if (!ForThisCall(call_id, "OnJoinedCountObserved")) {
    return;
  }
  JoinedCountHopInput in;
  in.n_joined = n_joined;
  in.on_hop_for_call = IsOnSfuForCall(call_id);
  in.migrate_in_flight = path_.InFlight();
  in.attach_wait_for_call = path_.AttachWaiting() && call_id == call_id_;
  if (auto session = sessions_.LoadSession(call_id); session && session->has_value()) {
    in.has_sfu_hint = (*session)->sfu_hint && !(*session)->sfu_hint->empty();
    in.planned_hop = (*session)->planned_hop.has_value();
  }
  if (in.planned_hop) {
    auto local = host_.local_account_identity();
    in.initiator_awaits_own_invitee =
        local && IsStickyInitiator(call_id, *local) && AwaitsOwnInviteeAccept(call_id, *local);
  }
  switch (DecideJoinedCountHop(in)) {
    case JoinedCountHopAction::None:
      return;
    case JoinedCountHopAction::SyncSubscriptions:
      SyncSfuSubscriptions(call_id); // the roster grew while on the hop: subscribe to late joiners
      return;
    case JoinedCountHopAction::SkipInFlight:
      log().info << "OnJoinedCountObserved skip SoftMigrate (in flight) n=" << n_joined
                 << " call_id=" << pp::logging::LogId(call_id);
      return;
    case JoinedCountHopAction::SkipAttachWait:
      // Re-entry would only bump the generation and thrash the inbox.
      log().info << "OnJoinedCountObserved skip SoftMigrate (attach wait) n=" << n_joined
                 << " call_id=" << pp::logging::LogId(call_id);
      reports_.Emit(hop_report::InboxSyncWanted{call_id_});
      return;
    case JoinedCountHopAction::AwaitJoinerAccept:
      log().info << "OnJoinedCountObserved: wait for the joiner's CallAccept (planned hop) n=" << n_joined
                 << " call_id=" << pp::logging::LogId(call_id);
      return;
    case JoinedCountHopAction::Migrate:
      break;
  }

  reports_.Emit(hop_report::MediaAttempted{call_id});
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.setting_up_group")});
  reports_.Emit(hop_report::Changed{call_id_});
  StepMove(call_id);
  const LiveRelayPath::Take take = path_.BeginTake();
  MaybeSoftMigrateToSfuAsync(
      call_id, SoftMigrateTrigger::JoinedCountObserved, {}, take.gen, [this, call_id, take](Roe<void> mig) {
        Defer([this, call_id, mig, take]() {
          if (!path_.EndTake(take)) {
            return; // superseded
          }
          if (SettleFinishedMigrate(call_id)) {
            return;
          }
          if (!mig) {
            log().warning << "MaybeSoftMigrateToSfu (roster) failed: " << mig.error().message;
            reports_.Emit(hop_report::MediaError{call_id_, mig.error().message, mig.error().user});
            // Do not LeaveCall here — attach-wait / inviter eject paths handle failure.
          } else {
            FlushNextTake();
            if (!path_.Seated()) {
              reports_.Emit(hop_report::InboxSyncWanted{call_id_});
            }
          }
          reports_.Emit(hop_report::Changed{call_id_});
        });
      });
}

Roe<void> CallHopPath::OnInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach,
                                          const std::string& sender) {
  if (!ForThisCall(call_id, "OnInboundSfuAttach")) {
    return {};
  }
  log().info << "OnInboundSfuAttach call_id=" << pp::logging::LogId(call_id)
             << " hop=" << pp::logging::LogId(attach.hop_peer_id)
             << " ma=" << (attach.hop_multiaddr.empty() ? "(empty)" : pp::logging::LogAddress(attach.hop_multiaddr))
             << " sfu=" << (path_.Seated() ? 1 : 0) << " inflight=" << (path_.InFlight() ? 1 : 0);
  if (!path_.Seated() && !group_relay_.relay.empty() && attach.hop_peer_id != group_relay_.relay &&
      !OwnerAttachIsAMove(group_relay_, GroupOwnerOf(call_id))) {
    // The owner numbers its moves (LS009 change 5): the group's relay is its last word, not an attach naming another.
    log().info << "OnInboundSfuAttach not the group's relay v" << group_relay_.version << "="
               << pp::logging::LogId(group_relay_.relay)
               << " — not taken hop=" << pp::logging::LogId(attach.hop_peer_id);
    return {};
  }
  if (!ExpectsInboundSfuAttach(call_id, attach)) {
    return {};
  }
  const bool moved = LeaveHopForOwnerMove(call_id, attach, sender); // a move leaves the old seat first
  StepPath(LivePathEvent::RelayAttach, call_id);
  if (!moved && SettleInboundSfuAttachWithoutDial(call_id, attach)) {
    return {};
  }
  StartInboundSfuAttach(call_id, attach);
  return {};
}

Roe<void> CallHopPath::OnInboundGroupRelay(const std::string& call_id, const CallGroupRelayDetail& notice,
                                           const std::string& sender) {
  if (!ForThisCall(call_id, "OnInboundGroupRelay")) {
    return {};
  }
  const std::string relay_now = path_.Seated() ? path_.AttachedRelay() : path_.AttachingRelay();
  const std::string owner = GroupOwnerOf(call_id);
  const GroupRelayStep step = DecideGroupRelayNotice(group_relay_, notice, sender, owner, relay_now);
  log().info << "OnInboundGroupRelay call_id=" << pp::logging::LogId(call_id) << " v" << notice.version << "="
             << pp::logging::LogId(notice.relay) << " from=" << pp::logging::LogId(sender)
             << " owner=" << pp::logging::LogId(owner) << " known=v" << group_relay_.version
             << " now=" << (relay_now.empty() ? "(none)" : relay_now) << " step="
             << (step == GroupRelayStep::Ignore   ? "ignore"
                 : step == GroupRelayStep::Record ? "record"
                                                  : "move");
  if (step == GroupRelayStep::Ignore) {
    if (!owner.empty() && sender != owner && notice.owner == sender && notice.version > 0) {
      early_group_relay_ = EarlyGroupRelay{notice, sender}; // the owner's leave may not have reached us yet
    }
    return {};
  }
  early_group_relay_.reset();
  group_relay_ = GroupRelayOf(notice);
  if (step == GroupRelayStep::Record) {
    return {};
  }
  TakeGroupRelay(call_id);
  return {};
}

bool CallHopPath::TakeGroupRelay(const std::string& call_id) {
  CallSfuAttachDetail attach;
  attach.call_id = call_id;
  attach.hop_peer_id = group_relay_.relay;
  attach.hop_multiaddr =
      group_relay_.relay_multiaddr.empty() ? ranking_.HopMultiaddr(group_relay_.relay) : group_relay_.relay_multiaddr;
  if (!ExpectsInboundSfuAttach(call_id, attach)) {
    return false; // a pair call by this device's count: kept (recorded) for when it waits for the relay
  }
  const bool moved = LeaveSeatForMove(call_id, group_relay_.relay); // a move leaves the old seat first
  StepPath(LivePathEvent::RelayAttach, call_id);
  if (!moved && SettleInboundSfuAttachWithoutDial(call_id, attach)) {
    return true;
  }
  StartInboundSfuAttach(call_id, attach);
  return true;
}

void CallHopPath::WaitForGroupRelay(const std::string& call_id) {
  if (!ForThisCall(call_id, "WaitForGroupRelay")) {
    return;
  }
  size_t n_joined = 0;
  if (auto joined = sessions_.CountJoined(call_id)) {
    n_joined = *joined;
  }
  JoinGroupWithoutHint(call_id, n_joined); // the attach wait, and the path waiting for the relay
  const std::string owner = GroupOwnerOf(call_id);
  if (group_relay_.version > 0 && !group_relay_.relay.empty() && !owner.empty() && group_relay_.owner == owner &&
      !path_.Seated() && !path_.InFlight()) {
    log().info << "waiting for the group's relay: taking the owner's v" << group_relay_.version << "="
               << pp::logging::LogId(group_relay_.relay) << " call_id=" << pp::logging::LogId(call_id);
    (void)TakeGroupRelay(call_id);
  }
}

bool CallHopPath::LeaveHopForOwnerMove(const std::string& call_id, const CallSfuAttachDetail& attach,
                                       const std::string& sender) {
  if (sender.empty() || !IsStickyInitiator(call_id, sender) || !OwnerAttachIsAMove(group_relay_, sender)) {
    return false; // not the owner's, or an owner that numbers its moves: its attach is its stream
  }
  return LeaveSeatForMove(call_id, attach.hop_peer_id);
}

bool CallHopPath::LeaveSeatForMove(const std::string& call_id, const std::string& relay) {
  if (!path_.Seated() || relay.empty() || path_.AttachedRelay().empty() || path_.AttachedRelay() == relay ||
      !path_.MayMigrate(LiveMigration::RelayMove)) {
    return false;
  }
  log().info << "owner moved the group " << pp::logging::LogId(path_.AttachedRelay()) << " → "
             << pp::logging::LogId(relay) << " call_id=" << pp::logging::LogId(call_id);
  session_.LeaveSeat(); // the owner's new relay is taken as the attach goes on
  notes_.NoteCallHop(call_id, {});
  return true;
}

void CallHopPath::OnGroupOwnerMayHaveChanged(const std::string& call_id) {
  if (!ForThisCall(call_id, "OnGroupOwnerMayHaveChanged")) {
    return;
  }
  const std::string owner = GroupOwnerOf(call_id);
  if (early_group_relay_ && early_group_relay_->sender == owner) {
    const EarlyGroupRelay early = *early_group_relay_;
    early_group_relay_.reset();
    log().info << "the new owner's notice came before the old owner's leave: applied now owner="
               << pp::logging::LogId(owner);
    (void)OnInboundGroupRelay(call_id, early.notice, early.sender);
  }
  auto local = host_.local_account_identity();
  if (!local || owner != *local || group_relay_.owner == *local || !path_.Seated() || path_.AttachedRelay().empty()) {
    return; // not ours to say, said already, or not on a relay
  }
  // The hand-over: the owner left (or V067 took it as gone); this device is the next by the rule. It names the relay
  // the group is on at one more than the number it knows, and answers the failure reports and re-picks from now.
  log().info << "group relay hand-over: this device is the owner now call_id=" << pp::logging::LogId(call_id);
  AnnounceGroupRelay(call_id, path_.AttachedRelay(), {});
}

std::string CallHopPath::GroupOwnerOf(const std::string& call_id) const {
  return call_queries::GroupOwner(sessions_, call_id);
}

void CallHopPath::AnnounceGroupRelay(const std::string& call_id, const std::string& relay,
                                     const std::string& relay_multiaddr) {
  auto local = host_.local_account_identity();
  if (!local || relay.empty() || !IsStickyInitiator(call_id, *local)) {
    return;
  }
  const CallGroupRelayDetail next = NextGroupRelay(
      group_relay_, call_id, relay, relay_multiaddr.empty() ? ranking_.HopMultiaddr(relay) : relay_multiaddr, *local);
  group_relay_ = GroupRelayOf(next);
  log().info << "group relay v" << next.version << "=" << pp::logging::LogId(relay)
             << " call_id=" << pp::logging::LogId(call_id);
  TellGroupRelay(call_id, {});
}

void CallHopPath::TellGroupRelay(const std::string& call_id, const std::string& to) {
  auto local = host_.local_account_identity();
  if (!local || group_relay_.version == 0 || group_relay_.owner != *local) {
    return; // nothing numbered, or not ours to say
  }
  CallGroupRelayDetail notice;
  notice.call_id = call_id;
  notice.version = group_relay_.version;
  notice.relay = group_relay_.relay;
  notice.relay_multiaddr = group_relay_.relay_multiaddr;
  notice.owner = group_relay_.owner;
  auto detail = CallControlCodec::EncodeGroupRelay(notice);
  if (!detail) {
    return;
  }
  if (to.empty()) {
    (void)host_.fan_out_joined(call_id, CallControlType::CallGroupRelay, *detail, "", *local);
  } else {
    (void)host_.send_direct(to, CallControlType::CallGroupRelay, *detail, "");
  }
}

bool CallHopPath::ExpectsInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach) const {
  const auto arming_ports = arming_.Get();
  if (!IsActiveCallForTopology(call_id)) {
    log().info << "OnInboundSfuAttach ignored (not active call) call_id=" << pp::logging::LogId(call_id)
               << " media_active=" << pp::logging::LogId(engine_->RunningSessionForLog());
    return false;
  }
  // 1:1 must stay on call-media duplex. Owner SoftMigrate / inflated roster can still fan
  // CallSfuAttach; accepting it races ScheduleStartDirectMedia (intermittent hop sound → "direct").
  // Allow only when Status arms Topology (V037) or we are waiting / SoftMigrating this call.
  InboundAttachInput in;
  in.active_call = true;
  if (auto joined = sessions_.CountJoined(call_id)) {
    in.n_joined = *joined;
  }
  in.status_allows_hop = !arming_ports->IsBound() || arming_ports->hop_ops_allowed();
  in.attach_wait_for_call = path_.AttachWaiting() && call_id == call_id_;
  in.flight_for_call = path_.InFlight() && call_id == call_id_;
  in.on_hop = path_.Seated();
  const bool expect_group_attach = ExpectsGroupAttach(in);
  if (!expect_group_attach) {
    log().info << "OnInboundSfuAttach ignored (1:1 / hop not armed) call_id=" << pp::logging::LogId(call_id)
               << " n_joined=" << in.n_joined << " hop=" << pp::logging::LogId(attach.hop_peer_id) << " arming="
               << (arming_ports->IsBound() && arming_ports->arming_debug_name ? arming_ports->arming_debug_name()
                                                                              : "null");
  }
  return expect_group_attach;
}

void CallHopPath::DeferInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach) {
  // One take, one next (live-sessions DESIGN): it waits for the flight; the notice's publisher is noted now.
  NoteRemotePublisherFromAttach(attach);
  if (!path_.HoldNext({LiveRelayPath::NextTake::Kind::Attach, attach.hop_peer_id, attach.hop_multiaddr,
                       attach.publisher_stream_id, group_relay_.version})) {
    log().info << "OnInboundSfuAttach not held (a newer take waits) call_id=" << pp::logging::LogId(call_id)
               << " hop=" << pp::logging::LogId(attach.hop_peer_id);
  }
}

void CallHopPath::HoldMove(const std::string& prefer) {
  (void)path_.HoldNext({LiveRelayPath::NextTake::Kind::Move, prefer, {}, 0, group_relay_.version});
}

void CallHopPath::FlushNextTake() {
  auto next = path_.TakeNext();
  if (!next) {
    return;
  }
  if (next->kind == LiveRelayPath::NextTake::Kind::Move) {
    RunHeldMove(call_id_, next->relay);
    return;
  }
  CallSfuAttachDetail attach;
  attach.call_id = call_id_;
  attach.hop_peer_id = next->relay;
  attach.hop_multiaddr = next->relay_addr;
  attach.publisher_stream_id = next->stream;
  if (IsOnSfuForCall(call_id_)) {
    NoteRemotePublisherFromAttach(attach);
    SyncSfuSubscriptions(call_id_);
    return;
  }
  log().info << "FlushNextTake call_id=" << pp::logging::LogId(call_id_)
             << " hop=" << pp::logging::LogId(attach.hop_peer_id);
  (void)OnInboundSfuAttach(call_id_, attach);
}

bool CallHopPath::SettleInboundSfuAttachWithoutDial(const std::string& call_id, const CallSfuAttachDetail& attach) {
  if (path_.Seated() && engine_->Runs()) {
    // Already attached (duplicate fan-out / late roster / peer publisher announce).
    NoteRemotePublisherFromAttach(attach);
    SyncSfuSubscriptions(call_id);
    ClearSfuAttachWait();
    reports_.Emit(hop_report::Activity{call_id_, {}});
    reports_.Emit(hop_report::Changed{call_id_});
    return true;
  }
  // An attach already dialing (the take in flight, or a pick's relay even if path_.InFlight() briefly
  // cleared): same hop coalesces; a different hop waits — never a parallel Detach.
  const bool dialing = !path_.DialingRelay().empty();
  const std::string in_flight_hop = dialing ? path_.DialingRelay() : path_.AttachingRelay();
  if (dialing || !in_flight_hop.empty()) {
    if (in_flight_hop == attach.hop_peer_id) {
      log().info << "OnInboundSfuAttach coalesce (attaching same hop) call_id=" << pp::logging::LogId(call_id)
                 << " hop=" << pp::logging::LogId(attach.hop_peer_id);
    } else {
      DeferInboundSfuAttach(call_id, attach);
      log().info << "OnInboundSfuAttach deferred (attach in flight) call_id=" << pp::logging::LogId(call_id)
                 << " in_flight_hop=" << in_flight_hop << " requested=" << pp::logging::LogId(attach.hop_peer_id);
    }
    BeginSfuAttachWait(call_id);
    return true;
  }
  // SoftMigrate PickHop may be mid-AcceptAndAttach. Bumping gen Detach's that stream and races
  // libp2p asio (Moto SIGSEGV on pp-worker). Defer until SoftMigrate clears in-flight.
  if (path_.InFlight()) {
    if (call_id != call_id_) {
      log().info << "OnInboundSfuAttach ignored (SoftMigrate in flight for other call)"
                 << " pending_call=" << pp::logging::LogId(call_id_) << " call_id=" << pp::logging::LogId(call_id);
      return true;
    }
    DeferInboundSfuAttach(call_id, attach);
    log().info << "OnInboundSfuAttach deferred (SoftMigrate in flight) call_id=" << pp::logging::LogId(call_id);
    BeginSfuAttachWait(call_id);
    reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.connecting_media_relay")});
    reports_.Emit(hop_report::Changed{call_id_});
    return true;
  }
  return RefusePrivateHopMultiaddr(call_id, attach);
}

bool CallHopPath::RefusePrivateHopMultiaddr(const std::string& call_id, const CallSfuAttachDetail& attach) {
  // Cross-net: PreferLocal often fans a private LAN MA. Fail fast and ask owner to re-pick a
  // shared public hop instead of waiting for media-relay timeout.
  if (attach.hop_multiaddr.empty() || !mesh::MultiaddrHasPrivateIpv4Host(attach.hop_multiaddr)) {
    return false;
  }
  const bool may_dial = GuestMayDialPrivateHopMa(attach.hop_multiaddr, ranking_.LocalAdvertiseMas());
  const bool lan_hop = relay_deps_.peer_lan_confirmed && relay_deps_.peer_lan_confirmed(attach.hop_peer_id);
  if (may_dial && lan_hop) {
    return false;
  }
  log().warning << "OnInboundSfuAttach skip private hop MA hop=" << pp::logging::LogId(attach.hop_peer_id)
                << " ma=" << pp::logging::LogAddress(attach.hop_multiaddr) << " may_dial=" << (may_dial ? 1 : 0)
                << " lan_hop=" << (lan_hop ? 1 : 0);
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.looking_for_another_path")});
  reports_.Emit(hop_report::Changed{call_id_});
  ReportSfuAttachFailedToInitiator(call_id, attach.hop_peer_id, "hop multiaddr not reachable (private)");
  return true;
}

void CallHopPath::StartInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach) {
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.connecting_media_relay")});
  reports_.Emit(hop_report::Changed{call_id_});
  const LiveRelayPath::Take take = path_.BeginTake();
  AttachLocalToSfuAsync(call_id, attach, [this, call_id, attach, take](Roe<void> ok) {
    const bool superseded = !path_.TakeCurrent(take);
    if (superseded) {
      log().info << "OnInboundSfuAttach worker gen moved want=" << take.gen << " have=" << path_.Generation()
                 << " attached=" << (path_.Seated() ? 1 : 0) << " ok=" << (ok ? 1 : 0);
    }
    Defer([this, call_id, attach, take, superseded, ok]() {
      if (superseded) {
        FinishSupersededInboundSfuAttach(call_id, take, ok);
      } else {
        FinishInboundSfuAttach(call_id, attach, take, ok);
      }
    });
  });
}

void CallHopPath::FinishInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach,
                                         const LiveRelayPath::Take& take, const Roe<void>& ok) {
  if (!path_.EndTake(take)) {
    return; // superseded
  }
  if (ok) {
    path_.ClearNext(LiveRelayPath::NextTake::Kind::Attach);
    SyncSfuSubscriptions(call_id);
    reports_.Emit(hop_report::Activity{call_id_, {}});
    reports_.Emit(hop_report::Changed{call_id_});
    return;
  }
  if (path_.Seated() && engine_->Runs()) {
    SyncSfuSubscriptions(call_id);
    reports_.Emit(hop_report::Changed{call_id_});
    return;
  }
  reports_.Emit(hop_report::MediaError{call_id_, ok.error().message, ok.error().user});
  log().warning << "AttachLocalToSfu (inbound) failed: " << ok.error().message;
  // V029: ask owner to re-pick or refuse — keep attach-wait for a re-fan-out.
  ReportSfuAttachFailedToInitiator(call_id, attach.hop_peer_id, ok.error().message);
  BeginSfuAttachWait(call_id);
  reports_.Emit(hop_report::Changed{call_id_});
}

void CallHopPath::FinishSupersededInboundSfuAttach(const std::string& call_id, const LiveRelayPath::Take& take,
                                                   const Roe<void>& ok) {
  const bool duplex = IsOnSfuForCall(call_id);
  const bool owns_flight = path_.OwnsFlight(take.gen); // fenced off, yet nothing else claimed the flight since
  if (owns_flight || duplex) {
    path_.ReleaseFlight();
  }
  if (duplex) {
    // Attach finished (StartDuplex may still be settling on another worker).
    path_.ClearNext(LiveRelayPath::NextTake::Kind::Attach);
    ClearSfuAttachWait();
    SyncSfuSubscriptions(call_id);
    reports_.Emit(hop_report::Activity{call_id_, {}});
  } else {
    if (owns_flight) {
      FlushNextTake();
    }
    // Never ReportSfuAttachFailed under a superseded gen — that makes the owner RefuseGuest →
    // CallHopRefuse → LeaveCall mid-call (dogfood: Connected then aborted). Wait for a fresh fan-out.
    if (!ok) {
      BeginSfuAttachWait(call_id);
    }
  }
  reports_.Emit(hop_report::Changed{call_id_});
}

std::vector<std::string> CallHopPath::DialableHopPeerIds() const {
  std::vector<std::string> out;
  for (const LiveRelayCandidate& hop : policy_.RelayCandidates(call_id_)) {
    if (hop.peer_id.empty()) {
      continue;
    }
    if (hop.dialable || (relay_deps_.dial && relay_deps_.dial->IsDialable(hop.peer_id))) {
      out.push_back(hop.peer_id);
    }
  }
  return out;
}

void CallHopPath::ReportSfuAttachFailedToInitiator(const std::string& call_id, const std::string& failed_hop,
                                                   const std::string& error) {
  if (!call_id.empty() && (inbound_gate_.last_failed && call_id == call_id_) &&
      failed_hop == inbound_gate_.last_fail_hop) {
    log().debug << "ReportSfuAttachFailed deduped call_id=" << pp::logging::LogId(call_id) << " hop=" << failed_hop;
    return;
  }
  auto local = host_.local_account_identity();
  if (!local) {
    return;
  }
  auto participants = sessions_.ListParticipants(call_id);
  if (!participants) {
    return;
  }
  std::vector<SoftMigrateJoinedPeer> joined_peers;
  for (const CallParticipant& p : *participants) {
    if (p.state != CallParticipantState::Joined) {
      continue;
    }
    SoftMigrateJoinedPeer peer;
    peer.identity = p.identity;
    peer.joined_at = p.joined_at;
    joined_peers.push_back(std::move(peer));
  }
  const std::string initiator = SelectCallInitiator(joined_peers);
  if (initiator.empty() || initiator == *local) {
    // Local is initiator (or unknown): cannot ask self — leave with friendly copy.
    reports_.Emit(WordedError(call_id_, "call.error.hop_unreachable_guest"));
    ClearSfuAttachWait();
    reports_.Emit(hop_report::LeaveWanted{call_id});
    return;
  }

  LiveSeatTrouble trouble{failed_hop, error,
                          CapGuestHopPreferences(DialableHopPeerIds(), failed_hop, kMaxGuestHopPreferences)};
  trouble.report_id = util::GenerateUuid();
  inbound_gate_.last_failed = true;
  inbound_gate_.last_fail_hop = failed_hop;
  inbound_gate_.open_report_id = trouble.report_id;
  inbound_gate_.report_superseded = false;
  log().info << "ReportSfuAttachFailed to initiator=" << pp::logging::LogId(initiator)
             << " prefs=" << trouble.reachable.size() << " report_id=" << trouble.report_id;
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.looking_for_another_path")});
  reports_.Emit(hop_report::Changed{call_id_});
  signals_.Send(call_id, {initiator}, std::move(trouble));
}

void CallHopPath::CloseOpenReport(const char* why) {
  // A new attempt: its failure is a new one, reported (with its own id) even on the same hop — the owner's retry of
  // that hop (V069) waits for it, to refuse once the retries run out.
  inbound_gate_.last_failed = false;
  inbound_gate_.last_fail_hop.clear();
  if (inbound_gate_.open_report_id.empty()) {
    return;
  }
  log().info << "attach failure report closed (" << why << ") report_id=" << inbound_gate_.open_report_id
             << " call_id=" << pp::logging::LogId(call_id_);
  inbound_gate_.open_report_id.clear();
  inbound_gate_.report_superseded = true;
}

void CallHopPath::RefuseGuestNoSharedHop(const std::string& call_id, const std::string& guest_identity,
                                         const std::string& in_reply_to) {
  // As the next event, never on the path that found it (call-control once arrived on the IO worker —
  // SoftMigrate dogfood: malloc corruption / abort when refusing Samsung mid PreferLocal).
  outbox_.Emit(hop_path_event::RefuseGuest{call_id, guest_identity, in_reply_to});
}

void CallHopPath::RefuseGuest(const hop_path_event::RefuseGuest& refuse_event) {
  const std::string& call_id = refuse_event.call_id;
  const std::string& guest_identity = refuse_event.guest_identity;
  log().info << "CallHopRefuse to guest=" << pp::logging::LogId(guest_identity)
             << " in_reply_to=" << (refuse_event.in_reply_to.empty() ? "(none)" : refuse_event.in_reply_to);
  signals_.Send(call_id, {guest_identity},
                LiveSeatRefused{guest_identity, LiveSeatRefusal::NoSharedRelay, refuse_event.in_reply_to});
  std::string display = guest_identity;
  if (auto hit = contacts_.FindByIdentity(guest_identity); hit && hit->has_value()) {
    const std::string title = FormatContactTitle(**hit);
    if (!title.empty()) {
      display = title;
    }
  }
  const std::string owner_toast = Localized("call.error.hop_unreachable_owner", {{"name", display}});
  EjectParticipantAfterMigrateFailure(call_id, guest_identity, owner_toast, owner_toast);
}

bool CallHopPath::ForThisCall(const std::string& call_id, const char* what) const {
  if (call_id == call_id_) {
    return true;
  }
  log().warning << what << " for call_id=" << pp::logging::LogId(call_id)
                << " on the group path of call_id=" << pp::logging::LogId(call_id_) << " (ignored)";
  return false;
}

void CallHopPath::SetOutbox(OwnerOutbox<HopPathEvent> outbox) {
  outbox_ = std::move(outbox);
  // A watch running is taken again with this outbox (its observer holds the one it was given).
  Seat().SetOutbox(
      outbox_.For<LiveRelaySeatEvent>([](LiveRelaySeatEvent event) { return HopPathEvent{std::move(event)}; }));
  migrate_outbox_ = outbox_.For<HopMigrateEvent>([](HopMigrateEvent event) { return HopPathEvent{std::move(event)}; });
  path_.SetOutbox(
      outbox_.For<LiveRelayPathEvent>([](LiveRelayPathEvent event) { return HopPathEvent{std::move(event)}; }));
}

void CallHopPath::HandlePathEvent(LiveRelayPathEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_relay_path_event::AttachWaitDue>) {
          if (path_.OnAttachWaitDue(e)) {
            OnAttachWaitTimerFire();
          }
        } else if constexpr (std::is_same_v<E, live_relay_path_event::RetryDue>) {
          path_.OnReattachRetry(path_.OnRetryDue(e));
        } else if constexpr (std::is_same_v<E, live_relay_path_event::AnnounceDue>) {
          path_.OnAnnounceDue(e, path_.Seated() && engine_->Runs(), channel_->LocalStreamId());
        } else if constexpr (std::is_same_v<E, live_relay_path_event::LivenessDue>) {
          OnLivenessDue(e);
        } else if constexpr (std::is_same_v<E, live_relay_path_event::Continue>) {
          path_.OnContinue(e);
        } else {
          static_assert(!sizeof(E), "handle every LiveRelayPathEvent");
        }
      },
      event);
}

void CallHopPath::Handle(HopPathEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, LiveRelaySeatEvent>) {
          path_.OnSeatEvent(e);
        } else if constexpr (std::is_same_v<E, LiveRelayPathEvent>) {
          HandlePathEvent(e);
        } else if constexpr (std::is_same_v<E, hop_path_event::RefuseGuest>) {
          RefuseGuest(e);
        } else if constexpr (std::is_same_v<E, hop_path_event::Continue>) {
          steps_.Run(e.id);
        } else if constexpr (std::is_same_v<E, hop_path_event::SeatLostLong>) {
          OnSeatLostLong(e);
        } else if constexpr (std::is_same_v<E, hop_path_event::PeerProbed>) {
          OnPeerProbed(e);
        } else if constexpr (std::is_same_v<E, hop_path_event::ProbeDue>) {
          OnProbeDue(e);
        } else if constexpr (std::is_same_v<E, HopMigrateEvent>) {
          HandleMigrateEvent(e);
        } else {
          static_assert(!sizeof(E), "handle every HopPathEvent");
        }
      },
      event);
}

void CallHopPath::Defer(std::function<void()> step) {
  // A hop flow's finish step runs as the next event, never inside the flow that reported it.
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  outbox_.Emit(hop_path_event::Continue{steps_.Store(std::move(step))});
}

void CallHopPath::OnInboundSfuAttachFailed(const CallSfuAttachFailedDetail& detail) {
  if (!ForThisCall(detail.call_id, "OnInboundSfuAttachFailed")) {
    return;
  }
  auto local = host_.local_account_identity();
  HopFailureInput in;
  in.sticky_initiator = local && IsStickyInitiator(detail.call_id, *local);
  if (!in.sticky_initiator) {
    return;
  }
  in.guest = detail.identity;
  const std::string& guest = in.guest;
  if (auto moved = hop_hint_repicked_.find(guest); moved != hop_hint_repicked_.end()) {
    in.already_moved_guest_to_failed_hop = moved->second == detail.failed_hop_peer_id;
  }
  if (!in.already_moved_guest_to_failed_hop) {
    // V050: everyone moves, so the new hop must be one the other members reached too (their accept
    // reports; members without a report do not constrain).
    const std::vector<std::string> guest_prefs = planning_.UsableForMembers(
        detail.call_id, JoinedMembersOtherThan(detail.call_id, guest), detail.preferred_hop_peer_ids);
    in.owner = DecideHopHintOwnerAction(guest_prefs, DialableHopPeerIds(), detail.failed_hop_peer_id);
    if (in.owner.action == HopHintOwnerAction::RePick) {
      in.may_leave_prefer_local = HopHintMayLeavePreferLocal(in.owner.preferred_hop_peer_id);
      in.on_pick = path_.Seated() && IsOnOrHintedHop(detail.call_id, in.owner.preferred_hop_peer_id);
    }
  }
  in.migrate_in_flight = path_.InFlight();
  // Seated on it ourselves, and not the relay this device hosts: a guest outside our LAN cannot reach that one, and
  // another try does not change it (V035).
  std::string own_relay;
  if (relay_deps_.relay) {
    if (auto pid = relay_deps_.relay->LocalPeerIdBase58()) {
      own_relay = *pid;
    }
  }
  in.failed_hop_is_ours = path_.Seated() && !detail.failed_hop_peer_id.empty() &&
                          detail.failed_hop_peer_id == path_.AttachedRelay() && detail.failed_hop_peer_id != own_relay;
  in.same_hop_retry_left = same_hop_retries_[guest] < kMaxSameHopRetries;
  const std::string& prefer = in.owner.preferred_hop_peer_id;
  switch (DecideHopFailure(in)) {
    case HopFailureAction::Ignore:
      log().warning << "Hop hint ignored (no guest) failed_hop=" << pp::logging::LogId(detail.failed_hop_peer_id);
      return;
    case HopFailureAction::RefuseGuest:
      log().warning << "Hop hint refuse guest=" << pp::logging::LogId(guest)
                    << " failed_hop=" << pp::logging::LogId(detail.failed_hop_peer_id)
                    << " prefer=" << pp::logging::LogId(prefer)
                    << " moved_before=" << (in.already_moved_guest_to_failed_hop ? 1 : 0)
                    << " keep_prefer_local=" << (in.may_leave_prefer_local ? 0 : 1);
      RefuseGuestNoSharedHop(detail.call_id, guest, detail.report_id);
      return;
    case HopFailureAction::RetrySameHop: {
      // The hop works for the group: the joiner's network may have been away for a moment (a handover). Send the
      // joiner alone its attach again; it reports again if that fails, and the retries run out.
      const int attempt = ++same_hop_retries_[guest];
      log().info << "Hop hint retry same hop=" << pp::logging::LogId(detail.failed_hop_peer_id)
                 << " guest=" << pp::logging::LogId(guest) << " attempt=" << attempt << "/" << kMaxSameHopRetries
                 << " report_id=" << detail.report_id;
      signals_.Send(detail.call_id, {guest},
                    LiveSeatNotice{detail.failed_hop_peer_id, ranking_.HopMultiaddr(detail.failed_hop_peer_id),
                                   PublisherStreamIdForLocal()});
      TellGroupRelay(detail.call_id, guest);
      return;
    }
    case HopFailureAction::RefanOut:
      // Already SoftMigrated onto the pick: re-fan-out only (do not Detach again).
      log().info << "Hop hint no-op: already on prefer hop=" << pp::logging::LogId(prefer)
                 << " guest=" << pp::logging::LogId(guest);
      FanOutSfuAttachForHop(detail.call_id, prefer);
      SyncSfuSubscriptions(detail.call_id);
      reports_.Emit(hop_report::Activity{call_id_, {}});
      reports_.Emit(hop_report::Changed{call_id_});
      return;
    case HopFailureAction::Coalesce:
      HoldMove(prefer);
      log().info << "Hop hint coalesced prefer=" << pp::logging::LogId(prefer)
                 << " guest=" << pp::logging::LogId(guest);
      return;
    case HopFailureAction::Repick:
      break;
  }
  hop_hint_repicked_[guest] = prefer;
  StartHopHintRepick(detail.call_id, prefer, guest, detail.report_id);
}

bool CallHopPath::IsStickyInitiator(const std::string& call_id, const std::string& local_identity) const {
  return call_queries::IsStickyInitiator(sessions_, call_id, local_identity);
}

bool CallHopPath::HopHintMayLeavePreferLocal(const std::string& prefer_hop_peer_id) const {
  // PreferLocal LAN hop often unreachable for cross-net guests. If guest/owner share another
  // dialable hop (directory/org seed), SoftMigrate off PreferLocal onto that hop.
  if (!relay_deps_.relay || !relay_deps_.relay->IsLocalHopAttached()) {
    return true;
  }
  std::string local_pid;
  if (auto pid = relay_deps_.relay->LocalPeerIdBase58()) {
    local_pid = *pid;
  }
  if (prefer_hop_peer_id.empty() || prefer_hop_peer_id == local_pid) {
    return false;
  }
  log().info << "Hop hint PreferLocal → shared public hop re-pick prefer=" << pp::logging::LogId(prefer_hop_peer_id);
  return true;
}

bool CallHopPath::IsOnOrHintedHop(const std::string& call_id, const std::string& hop_peer_id) const {
  if (hop_peer_id == path_.AttachedRelay()) {
    return true;
  }
  auto session = sessions_.LoadSession(call_id);
  return session && session->has_value() && (*session)->sfu_hint && *(*session)->sfu_hint == hop_peer_id;
}

void CallHopPath::StartHopHintRepick(const std::string& call_id, const std::string& prefer, const std::string& guest,
                                     const std::string& report_id) {
  log().info << "Hop hint re-pick prefer=" << pp::logging::LogId(prefer) << " guest=" << pp::logging::LogId(guest);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.switching_media_path")});
  reports_.Emit(hop_report::Changed{call_id_});
  BeginSfuAttachWait(call_id);
  // A fresh take (LS009, S5e 5b): hints during a flight wait as the next take, so this bump fences only stale
  // continuations (V035's "never bump on a hop hint" predates that).
  const LiveRelayPath::Take take = path_.BeginTake();
  MaybeSoftMigrateToSfuAsync(call_id, SoftMigrateTrigger::IceRecover, prefer, take.gen,
                             [this, call_id, guest, report_id, take](Roe<void> mig) {
                               Defer([this, call_id, mig, guest, report_id, take]() {
                                 FinishHopHintRepick(call_id, guest, report_id, take, mig);
                               });
                             });
}

void CallHopPath::FinishHopHintRepick(const std::string& call_id, const std::string& guest,
                                      const std::string& report_id, const LiveRelayPath::Take& take,
                                      const Roe<void>& mig) {
  if (!path_.EndTake(take)) {
    return; // another take owns the flight
  }
  if (!mig) {
    // keep_prefer_local: SoftMigrate chose to stay on our own hop — the guest cannot reach it.
    if (mig.error().message != "keep_prefer_local") {
      log().warning << "Hop hint re-pick failed: " << mig.error().message;
    }
    RefuseGuestNoSharedHop(call_id, guest, report_id);
    return;
  }
  SyncSfuSubscriptions(call_id);
  reports_.Emit(hop_report::Activity{call_id_, {}});
  reports_.Emit(hop_report::Changed{call_id_});
  FlushNextTake();
}

void CallHopPath::OnInboundHopRefuse(const CallHopRefuseDetail& detail) {
  if (!ForThisCall(detail.call_id, "OnInboundHopRefuse")) {
    return;
  }
  if (!IsActiveCallForTopology(detail.call_id)) {
    log().info << "CallHopRefuse ignored (not active call) call_id=" << pp::logging::LogId(detail.call_id);
    return;
  }
  auto local = host_.local_account_identity();
  if (!local) {
    return;
  }
  if (!detail.identity.empty() && detail.identity != *local) {
    return;
  }
  HopRefuseInput refuse;
  refuse.in_reply_to = detail.in_reply_to;
  refuse.open_report_id = inbound_gate_.open_report_id;
  refuse.report_superseded = inbound_gate_.report_superseded;
  if (DecideHopRefuse(refuse) == HopRefuseAction::IgnoreStale) {
    // It answers a report we have moved past (an attach began since, 2026-12-06 lab nightly): that attach decides.
    log().info << "CallHopRefuse ignored (stale) call_id=" << pp::logging::LogId(detail.call_id)
               << " in_reply_to=" << (detail.in_reply_to.empty() ? "(none)" : detail.in_reply_to)
               << " open_report=" << (refuse.open_report_id.empty() ? "(none)" : refuse.open_report_id);
    return;
  }
  const std::string message = detail.message.empty() ? Localized("call.error.hop_unreachable_guest") : detail.message;
  reports_.Emit(hop_report::MediaError{call_id_, message, message}); // the owner's words, or ours
  log().warning << "CallHopRefuse call_id=" << pp::logging::LogId(detail.call_id) << " reason=" << detail.reason;
  ClearSfuAttachWait();
  reports_.Emit(hop_report::LeaveWanted{detail.call_id});
  reports_.Emit(hop_report::Changed{call_id_});
}

// --- The move to the hop and the attach (was CallHopMigrateWorkflow, V046/V047; merged by V057 6) ---

namespace {

std::string SoftMigrateNoHopMessage(const std::vector<std::string>& hop_failures) {
  const HopPickFailure failure = ClassifyHopPickFailures(hop_failures);
  if (failure == HopPickFailure::AllPayment) {
    return Localized("call.error.payment_unavailable_media");
  }
  std::string msg = Localized("call.error.no_media_relay_hop");
  if (failure != HopPickFailure::AllUndialable) {
    return msg;
  }
  const std::string tip = Localized(kPlatformNetworkHintKey);
  if (!tip.empty()) {
    msg += " ";
    msg += tip;
  }
  return msg;
}

} // namespace

/** One SoftMigrate hop pick: walked by TryPickHop / AttachPickedHop, each step holding it by shared_ptr. */
struct CallHopPath::HopPick {
  std::string call_id;
  uint64_t expected_gen = 0;
  std::string local_identity;
  std::string local_peer_id;
  std::optional<CallSession> session;
  std::vector<mesh::MeshHopCandidate> ranked;
  std::vector<std::string> failures;
  std::function<void(Roe<void>)> on_done;
};

void CallHopPath::MaybeSoftMigrateToSfuAsync(const std::string& call_id, SoftMigrateTrigger trigger,
                                             const std::string& prefer_hop_peer_id, uint64_t expected_gen,
                                             std::function<void(Roe<void>)> on_done) {
  if (!on_done) {
    return;
  }
  if (AppRuntime::IsShuttingDown()) {
    log().debug << "MaybeSoftMigrateToSfuAsync rejected: shutting down call_id=" << pp::logging::LogId(call_id);
    on_done(Error("shutdown in progress"));
    return;
  }
  if (!PassSoftMigrateArmingGate(call_id, trigger, prefer_hop_peer_id, on_done)) {
    return;
  }
  Defer([this, call_id, trigger, prefer_hop_peer_id, expected_gen, on_done = std::move(on_done)]() mutable {
    RunSoftMigrate(call_id, trigger, prefer_hop_peer_id, expected_gen, std::move(on_done));
  });
}

bool CallHopPath::PassSoftMigrateArmingGate(const std::string& call_id, SoftMigrateTrigger trigger,
                                            const std::string& prefer_hop_peer_id,
                                            const std::function<void(Roe<void>)>& on_done) {
  const auto arming_ports = arming_.Get();
  // V037/V048: SoftMigrate from Direct* enters Migrating only when N≥3 (or IceRecover / prefer).
  // Relay-cap nudge used expected_gen=0 and promoted 1:1 DirectConnecting → Migrating PreferLocal
  // while the peer stayed on circuit — dogfood "Connecting group media…" vs Connecting.
  SoftMigrateArmingInput in;
  in.arming_bound = arming_ports->IsBound();
  if (in.arming_bound) {
    if (auto joined = sessions_.CountJoined(call_id)) {
      in.n_joined = *joined;
    }
    in.trigger = trigger;
    in.prefer_named = !prefer_hop_peer_id.empty();
    in.soft_migrate_may_arm = arming_ports->soft_migrate_may_arm && arming_ports->soft_migrate_may_arm();
    in.migrate_ops_allowed = arming_ports->hop_ops_allowed && arming_ports->hop_ops_allowed();
  }
  const char* arming_name =
      in.arming_bound && arming_ports->arming_debug_name ? arming_ports->arming_debug_name() : "?";
  switch (DecideSoftMigrateArming(in)) {
    case SoftMigrateArming::Proceed:
      return true;
    case SoftMigrateArming::ArmAndProceed:
      StepMove(call_id); // reports Migrating
      return true;
    case SoftMigrateArming::StayDirect:
      log().info << "MaybeSoftMigrateToSfuAsync skipped (1:1 stay Direct) call_id=" << pp::logging::LogId(call_id)
                 << " n_joined=" << in.n_joined << " arming=" << arming_name
                 << " trigger=" << static_cast<int>(trigger);
      on_done(Roe<void>());
      return false;
    case SoftMigrateArming::NotArmed:
      log().info << "MaybeSoftMigrateToSfuAsync skipped (hop not armed) call_id=" << pp::logging::LogId(call_id)
                 << " arming=" << arming_name;
      on_done(Error("hop path not armed"));
      return false;
  }
  return true;
}

void CallHopPath::RunSoftMigrate(const std::string& call_id, SoftMigrateTrigger trigger,
                                 const std::string& prefer_hop_peer_id, uint64_t expected_gen,
                                 std::function<void(Roe<void>)> on_done) {
  if (!path_.IsGenerationCurrent(expected_gen)) {
    log().info << "SoftMigrate skip stale gen want=" << expected_gen << " have=" << path_.Generation()
               << " call_id=" << pp::logging::LogId(call_id);
    on_done(Roe<void>());
    return;
  }
  const bool repick = !prefer_hop_peer_id.empty();
  if (!repick && path_.LiveOnSeat()) {
    SyncSfuSubscriptions(call_id);
    on_done(Roe<void>());
    return;
  }
  if (!repick && !path_.MayMigrate(LiveMigration::PairToRelay)) {
    log().info << "SoftMigrate skipped: the session may not move onto a relay call_id=" << pp::logging::LogId(call_id);
    on_done(Roe<void>());
    return;
  }
  if (!relay_deps_.relay || !relay_deps_.dial) {
    on_done(Error("media_relay not available"));
    return;
  }
  auto local = host_.local_account_identity();
  if (!local) {
    on_done(local.error());
    return;
  }
  auto participants = sessions_.ListParticipants(call_id);
  if (!participants) {
    on_done(participants.error());
    return;
  }

  auto pick = std::make_shared<HopPick>();
  pick->call_id = call_id;
  pick->expected_gen = expected_gen;
  pick->local_identity = *local;
  pick->on_done = std::move(on_done);
  if (auto session = sessions_.LoadSession(call_id); session && session->has_value()) {
    pick->session = **session;
  }

  if (!repick) {
    const SoftMigrateAction action = DecideFirstSoftMigrate(*pick, trigger, *participants);
    if (action == SoftMigrateAction::NoOp) {
      SyncSfuSubscriptions(call_id);
      pick->on_done(Roe<void>());
      return;
    }
    if (action == SoftMigrateAction::WaitForAttach) {
      reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.waiting_for_media_path")});
      // Owner may have already fan-out CallSfuAttach; do not sit behind TailSync-starved polls.
      reports_.Emit(hop_report::InboxSyncWanted{call_id_});
      reports_.Emit(hop_report::Changed{call_id_});
      pick->on_done(Roe<void>());
      return;
    }
  } else if (path_.Seated() && SettleRepickOnCurrentHop(*pick, prefer_hop_peer_id)) {
    return;
  }

  pick->ranked = RankHopsForSoftMigrate(*pick, prefer_hop_peer_id);
  if (pick->ranked.empty()) {
    pick->on_done(UserError(Localized("call.error.no_media_relay_hop")));
    return;
  }
  reports_.Emit(hop_report::Activity{
      call_id_, repick ? Localized("call.status.switching_media_path") : Localized("call.status.finding_media_path")});
  reports_.Emit(hop_report::Changed{call_id_});
  pick->failures.reserve(pick->ranked.size());
  TryPickHop(std::move(pick), 0);
}

SoftMigrateAction CallHopPath::DecideFirstSoftMigrate(const HopPick& pick, SoftMigrateTrigger trigger,
                                                      const std::vector<CallParticipant>& participants) {
  SoftMigrateDecisionInput decision_in;
  decision_in.local_identity = pick.local_identity;
  std::vector<SoftMigrateJoinedPeer> joined_peers;
  for (const CallParticipant& p : participants) {
    if (p.state != CallParticipantState::Joined) {
      continue;
    }
    decision_in.joined_identities.push_back(p.identity);
    SoftMigrateJoinedPeer peer;
    peer.identity = p.identity;
    peer.joined_at = p.joined_at;
    joined_peers.push_back(std::move(peer));
  }
  decision_in.initiator_identity = SelectCallInitiator(joined_peers);
  decision_in.sfu_hint_empty = !pick.session || !pick.session->sfu_hint || pick.session->sfu_hint->empty();
  decision_in.trigger = trigger;
  decision_in.already_on_sfu = path_.LiveOnSeat();

  // The owner picks; everyone else waits for its CallSfuAttach (V050). Who hosts is the owner's ranking
  // (durable relays first, its own Node on a confirmed LAN) — never a reason for a second picker or for
  // the owner to wait.
  const SoftMigrateAction action = DecideSoftMigrate(decision_in);
  log().info << "SoftMigrate decide action=" << static_cast<int>(action) << " trigger=" << static_cast<int>(trigger)
             << " joined=" << decision_in.joined_identities.size()
             << " initiator=" << pp::logging::LogId(decision_in.initiator_identity)
             << " local=" << pp::logging::LogId(pick.local_identity) << " call_id=" << pp::logging::LogId(pick.call_id);
  return action;
}

bool CallHopPath::SettleRepickOnCurrentHop(HopPick& pick, const std::string& prefer_hop_peer_id) {
  const std::string& call_id = pick.call_id;
  RepickOnHopInput in;
  in.current_hop = !path_.AttachedRelay().empty()           ? path_.AttachedRelay()
                   : pick.session && pick.session->sfu_hint ? *pick.session->sfu_hint
                                                            : std::string();
  in.prefer_hop = prefer_hop_peer_id;
  if (auto pid = relay_deps_.relay->LocalPeerIdBase58()) {
    in.local_peer_id = *pid;
  }
  in.local_hop_attached = relay_deps_.relay->IsLocalHopAttached();
  in.prefer_dialable =
      relay_deps_.dial && !prefer_hop_peer_id.empty() &&
      (relay_deps_.dial->IsDialable(prefer_hop_peer_id) || !ranking_.HopMultiaddr(prefer_hop_peer_id).empty());
  const RepickOnHopAction action = DecideRepickOnHop(in);
  switch (action) {
    case RepickOnHopAction::StayOnNamedHop:
    case RepickOnHopAction::KeepCurrentHop:
      log().info << "SoftMigrate re-pick no-op: "
                 << (action == RepickOnHopAction::StayOnNamedHop ? "already on prefer" : "keep attached")
                 << " hop=" << in.current_hop << " call_id=" << pp::logging::LogId(call_id);
      FanOutSfuAttachForHop(call_id, in.current_hop);
      SyncSfuSubscriptions(call_id);
      if (action == RepickOnHopAction::StayOnNamedHop) {
        reports_.Emit(hop_report::Activity{call_id_, {}});
        reports_.Emit(hop_report::Changed{call_id_});
      }
      pick.on_done(Roe<void>());
      return true;
    case RepickOnHopAction::KeepPreferLocal:
      log().info << "SoftMigrate re-pick no-op: keep PreferLocal call_id=" << pp::logging::LogId(call_id)
                 << " prefer=" << pp::logging::LogId(prefer_hop_peer_id);
      SyncSfuSubscriptions(call_id);
      pick.on_done(Error("keep_prefer_local"));
      return true;
    case RepickOnHopAction::KeepNotDialable:
      log().warning << "SoftMigrate re-pick aborted: prefer hop not dialable, keep current SFU hop="
                    << pp::logging::LogId(prefer_hop_peer_id);
      SyncSfuSubscriptions(call_id);
      pick.on_done(Roe<void>());
      return true;
    case RepickOnHopAction::Detach:
      break;
  }
  if (!path_.MayMigrate(LiveMigration::RelayMove)) {
    log().info << "SoftMigrate re-pick no-op: the session may not move relays hop=" << in.current_hop
               << " call_id=" << pp::logging::LogId(call_id);
    SyncSfuSubscriptions(call_id);
    pick.on_done(Roe<void>());
    return true;
  }
  log().info << "SoftMigrate re-pick detach call_id=" << pp::logging::LogId(call_id)
             << " prefer=" << pp::logging::LogId(prefer_hop_peer_id)
             << " leaving_prefer_local=" << (in.local_hop_attached ? 1 : 0);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.switching_media_path")});
  reports_.Emit(hop_report::Changed{call_id_});
  session_.LeaveSeat(); // the pick goes on to take the next
  if (pick.session) {
    pick.session->sfu_hint.reset();
  }
  notes_.NoteCallHop(pick.call_id, {});
  return false;
}

std::vector<mesh::MeshHopCandidate> CallHopPath::RankHopsForSoftMigrate(HopPick& pick,
                                                                        const std::string& prefer_hop_peer_id) {
  if (auto pid = relay_deps_.relay->LocalPeerIdBase58()) {
    pick.local_peer_id = *pid;
  }
  const std::string local_ma = ranking_.LocalAdvertiseMa(pick.local_peer_id);
  const CallHopScope hop_scope = InferScopeForCall(pick.call_id, pick.local_identity);
  const bool lan_ok = LanReachabilityConfirmedForCall(pick.call_id, pick.local_identity);
  const bool prefer_local_flag =
      relay_deps_.prefer_local_as_hop && relay_deps_.relay->IsStarted() && !pick.local_peer_id.empty();
  if (prefer_local_flag && local_ma.empty()) {
    log().warning << "PreferLocal skipped: no advertise multiaddr for local hop";
  }
  auto ranked = SelectCallMediaHop(policy_.RelayCandidates(pick.call_id), hop_scope, pick.local_peer_id,
                                   prefer_local_flag, local_ma, lan_ok);
  log().info << "SoftMigrate PickHop scope=" << static_cast<int>(hop_scope) << " lan_ok=" << (lan_ok ? 1 : 0)
             << " prefer_local=" << (prefer_local_flag ? 1 : 0)
             << " first=" << pp::logging::LogId((ranked.empty() ? "" : ranked.front().peer_id))
             << " call_id=" << pp::logging::LogId(pick.call_id);
  if (!prefer_hop_peer_id.empty()) {
    return PreferNamedHopFirst(std::move(ranked), prefer_hop_peer_id);
  }
  if (pick.session && pick.session->planned_hop && !pick.session->planned_hop->peer_id.empty()) {
    ranked = PlannedHopFirst(std::move(ranked), *pick.session->planned_hop);
    log().info << "SoftMigrate planned hop first=" << pp::logging::LogId(pick.session->planned_hop->peer_id)
               << " call_id=" << pp::logging::LogId(pick.call_id);
  }
  return ranked;
}

void CallHopPath::TryPickHop(std::shared_ptr<HopPick> pick, size_t index) {
  if (!path_.IsGenerationCurrent(pick->expected_gen)) {
    log().info << "SoftMigrate abort mid-pick stale gen want=" << pick->expected_gen << " have=" << path_.Generation();
    pick->on_done(Roe<void>());
    return;
  }
  if (index >= pick->ranked.size()) {
    FailHopPick(*pick);
    return;
  }
  const mesh::MeshHopCandidate& hop = pick->ranked[index];
  const bool self_hop = !pick->local_peer_id.empty() && hop.peer_id == pick->local_peer_id;
  // Directory/org seeds publish MAs before Amp address-book learn — register then dial.
  if (!self_hop && relay_deps_.dial && !hop.multiaddr.empty() && !relay_deps_.dial->IsDialable(hop.peer_id)) {
    (void)relay_deps_.dial->RegisterEndpoint(hop.peer_id, hop.multiaddr);
  }
  if (!self_hop && relay_deps_.circuit_reach && relay_deps_.dial && !relay_deps_.dial->IsDialable(hop.peer_id)) {
    // Edge: the reach answers on another thread — it only reports; the pick goes on as the next event.
    const uint64_t id = steps_.Store([this, pick, index]() { AttachPickedHop(pick, index); });
    relay_deps_.circuit_reach->TryEnsureHopReachableAsync(
        hop.peer_id,
        [outbox = migrate_outbox_, id](mesh::CircuitReachRoe) { outbox.Emit(hop_migrate_event::Continue{id}); });
    return;
  }
  AttachPickedHop(std::move(pick), index);
}

void CallHopPath::FailHopPick(HopPick& pick) {
  if (pick.failures.empty()) {
    pick.on_done(UserError(Localized("call.error.no_media_relay_hop")));
    return;
  }
  std::string summary = "media_relay SoftMigrate failed (" + std::to_string(pick.failures.size()) + " hops): ";
  for (size_t i = 0; i < pick.failures.size(); ++i) {
    if (i > 0) {
      summary += " | ";
    }
    summary += pick.failures[i];
  }
  log().warning << summary;
  pick.on_done(UserError(SoftMigrateNoHopMessage(pick.failures)));
}

void CallHopPath::AttachPickedHop(std::shared_ptr<HopPick> pick, size_t index) {
  const mesh::MeshHopCandidate& hop = pick->ranked[index];
  const bool self_hop = !pick->local_peer_id.empty() && hop.peer_id == pick->local_peer_id;
  if (!self_hop && (!relay_deps_.dial || !relay_deps_.dial->IsDialable(hop.peer_id))) {
    const std::string detail = "hop not dialable (hop=" + hop.peer_id + ")";
    pick->failures.push_back(detail);
    log().warning << "SoftMigrate skip: " << detail;
    TryPickHop(std::move(pick), index + 1);
    return;
  }
  std::string hop_ma = hop.multiaddr;
  if (hop_ma.empty() && relay_deps_.dial) {
    if (auto ma = relay_deps_.dial->PreferredMultiaddr(hop.peer_id)) {
      hop_ma = *ma;
    }
  }
  log().info << "SoftMigrate try hop=" << pp::logging::LogId(hop.peer_id)
             << " affinity=" << static_cast<int>(hop.affinity) << " ma=" << (hop_ma.empty() ? "(circuit)" : hop_ma);
  // The dial starts inside AttachLocalToSfuAsync (one take in flight). If another hop is
  // already dialing, skip this candidate so SoftMigrate does not stall on coalesce no-op.
  if (!path_.DialingRelay().empty() && path_.DialingRelay() != hop.peer_id) {
    log().info << "SoftMigrate defer hop (a dial in flight) call_id=" << pp::logging::LogId(pick->call_id)
               << " hop=" << pp::logging::LogId(hop.peer_id)
               << " in_flight=" << pp::logging::LogId(path_.DialingRelay());
    TryPickHop(std::move(pick), index + 1);
    return;
  }
  path_.SetAttachingRelay(hop.peer_id);
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.connecting_media_relay")});
  reports_.Emit(hop_report::Changed{call_id_});
  CallSfuAttachDetail attach;
  attach.call_id = pick->call_id;
  attach.hop_peer_id = hop.peer_id;
  attach.hop_multiaddr = hop_ma;
  attach.publisher_stream_id = PublisherStreamIdForLocal();

  if (self_hop) {
    RecordPickedHop(*pick, hop.peer_id);
  }
  const std::string call_id = pick->call_id;
  AttachLocalToSfuAsync(call_id, attach, [this, pick, index, attach](Roe<void> attached) {
    OnPickedHopAttached(pick, index, attach, std::move(attached));
  });
}

void CallHopPath::OnPickedHopAttached(const std::shared_ptr<HopPick>& pick, size_t index,
                                      const CallSfuAttachDetail& attach, Roe<void> attached) {
  if (!attached) {
    std::string detail = attached.error().message;
    if (detail.find(attach.hop_peer_id) == std::string::npos) {
      detail += " (hop=" + attach.hop_peer_id + ")";
    }
    pick->failures.push_back(detail);
    log().warning << "SoftMigrate hop failed: " << detail;
    Defer([this, pick, index]() { TryPickHop(pick, index + 1); });
    return;
  }
  // Told to the others by the seat's own announce at its commit (and once more 2 s later), and by number (LS009
  // change 5): the group's relay is this pick.
  RecordPickedHop(*pick, attach.hop_peer_id);
  AnnounceGroupRelay(pick->call_id, attach.hop_peer_id, attach.hop_multiaddr);
  pick->on_done(Roe<void>());
}

void CallHopPath::RecordPickedHop(HopPick& pick, const std::string& hop_peer_id) {
  if (pick.session) {
    pick.session->sfu_hint = hop_peer_id;
  }
  notes_.NoteCallHop(pick.call_id, hop_peer_id);
}

mesh::MediaRelayAttachRequest CallHopPath::MakeRelayAttachRequest(const std::string& call_id,
                                                                  const CallSfuAttachDetail& attach) const {
  auto joined = sessions_.CountJoined(call_id);
  const int participants = joined ? static_cast<int>(*joined) : 2;
  const bool video_allowed = [&]() {
    if (auto session = sessions_.LoadSession(call_id); session && session->has_value()) {
      return (*session)->video_allowed;
    }
    return false;
  }();
  // Everyone in a group call publishes and subscribes: up its own media, down everyone else's.
  const int64_t up_bps = LiveAdaptation::QuoteWantUpBps(video_allowed);
  const int64_t down_bps = up_bps * std::max(1, participants - 1);
  return LiveRelaySeat::Request(LiveRole::PublisherAndSubscriber, call_id, participants, up_bps, down_bps,
                                attach.hop_peer_id, attach.hop_multiaddr);
}

// --- attach (start) -------------------------------------------------------------------------------

void CallHopPath::AttachLocalToSfuAsync(const std::string& call_id, const CallSfuAttachDetail& attach_in,
                                        std::function<void(Roe<void>)> on_done) {
  const auto arming_ports = arming_.Get();
  if (!on_done) {
    return;
  }
  LiveSeatAttach at;
  at.target = LiveSeatNotice{attach_in.hop_peer_id, attach_in.hop_multiaddr, attach_in.publisher_stream_id};
  at.gen_at_start = path_.Generation();
  if (!relay_deps_.relay || !relay_deps_.dial) {
    on_done(Error("media_relay not available"));
    return;
  }
  if (at.target.relay_peer_id.empty()) {
    on_done(Error("missing hop_peer_id"));
    return;
  }
  CloseOpenReport("an attach began");
  log().info << "AttachLocalToSfu begin call_id=" << pp::logging::LogId(call_id)
             << " hop=" << pp::logging::LogId(attach_in.hop_peer_id) << " ma="
             << (attach_in.hop_multiaddr.empty() ? "(empty)" : pp::logging::LogAddress(attach_in.hop_multiaddr))
             << " already_sfu=" << (path_.Seated() ? 1 : 0);
  // Same call already owns SFU duplex — never open a parallel AcceptAndAttach (Detach kills RX).
  if (path_.LiveOnSeat()) {
    log().info << "AttachLocalToSfu no-op already duplex call_id=" << pp::logging::LogId(call_id)
               << " hop=" << pp::logging::LogId(attach_in.hop_peer_id)
               << " attached_hop=" << pp::logging::LogId(path_.AttachedRelay());
    NoteRemotePublisherFromAttach(attach_in);
    SyncSfuSubscriptions(call_id);
    path_.SetAttachedRelay(attach_in.hop_peer_id);
    reports_.Emit(hop_report::Activity{call_id_, {}});
    on_done(Roe<void>());
    return;
  }
  if (auto claimed = ClaimHopAttachFlight(call_id, attach_in); !claimed || !*claimed) {
    on_done(claimed ? Roe<void>() : Roe<void>(claimed.error()));
    return;
  }
  on_done = ReleaseHopAttachFlightOnError(call_id, attach_in.hop_peer_id, std::move(on_done));
  if (auto keyed = LoadKey(at); !keyed) {
    on_done(keyed.error());
    return;
  }
  // Live takes the seat (our own relay, or the call's hop) and commits it, asking this path at each choice.
  session_.TakeSeat(std::move(at), std::move(on_done)); // the session's seat, on the relay calls picked
}

Roe<bool> CallHopPath::ClaimHopAttachFlight(const std::string& call_id, const CallSfuAttachDetail& attach) {
  if (attach.hop_peer_id.empty()) {
    return Error("attach rejected");
  }
  // One take in flight (live-sessions DESIGN, "One take, one next"): a pick names its relay (AttachingRelay) before
  // the dial starts here; the same relay already dialing is a parallel entry (coalesce), another relay's waits.
  switch (path_.BeginDial(attach.hop_peer_id)) {
    case LiveRelayPath::DialStart::OtherRelay:
      log().info << "AttachLocalToSfu coalesce (other hop in flight) call_id=" << pp::logging::LogId(call_id)
                 << " in_flight_hop=" << pp::logging::LogId(path_.DialingRelay())
                 << " requested=" << pp::logging::LogId(attach.hop_peer_id);
      DeferInboundSfuAttach(call_id, attach);
      BeginSfuAttachWait(call_id);
      return false;
    case LiveRelayPath::DialStart::SameRelay:
      log().info << "AttachLocalToSfu coalesce (same hop in flight) call_id=" << pp::logging::LogId(call_id)
                 << " hop=" << pp::logging::LogId(attach.hop_peer_id);
      path_.SetAttachingRelay(attach.hop_peer_id);
      NoteRemotePublisherFromAttach(attach);
      BeginSfuAttachWait(call_id);
      return false;
    case LiveRelayPath::DialStart::Started:
      break;
  }
  path_.SetAttachingRelay(attach.hop_peer_id);
  return true;
}

std::function<void(Roe<void>)> CallHopPath::ReleaseHopAttachFlightOnError(const std::string& call_id,
                                                                          const std::string& hop,
                                                                          std::function<void(Roe<void>)> on_done) {
  // Any failure clears the attach flight so SoftMigrate / inbound can retry.
  return [this, call_id, hop, on_done = std::move(on_done)](Roe<void> r) {
    if (!r) {
      if (path_.AttachingRelay() == hop) {
        path_.SetAttachingRelay({});
      }
      path_.EndDial(hop);
    }
    on_done(std::move(r));
  };
}

Roe<void> CallHopPath::LoadKey(LiveSeatAttach& at) {
  if (auto session = sessions_.LoadSession(call_id_); session && session->has_value()) {
    at.epoch = session->value().media_epoch;
  }
  if (!media_keys_) {
    // Fail closed: no key store means no media key — never a plaintext SFU attach.
    log().warning << "AttachLocalToSfu without media key store call_id=" << pp::logging::LogId(call_id_);
    return Error("call media key required for SFU");
  }
  if (auto key = media_keys_->LoadEpochKey(call_id_, at.epoch); key && key->has_value()) {
    at.key = **key;
  }
  if (at.key.empty()) {
    log().warning << "AttachLocalToSfu missing media key call_id=" << pp::logging::LogId(call_id_)
                  << " epoch=" << at.epoch;
    return Error("call media key required for SFU");
  }
  path_.TakeKey(at.epoch, at.key); // into the session's ring (live's; the key is calls' to mint and send)
  return {};
}

void CallHopPath::InstallMediaKey(const std::string& call_id, const CallMediaKeyOrigin origin) {
  if (call_id != call_id_ || !media_keys_) {
    return;
  }
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return;
  }
  const uint32_t epoch = (*session)->media_epoch;
  if (auto key = media_keys_->LoadEpochKey(call_id, epoch); key && key->has_value()) {
    // V068's hold for a key minted here is the session's (the relay leg's): it waits for the others' streams.
    (void)path_.InstallKey(epoch, **key, origin == CallMediaKeyOrigin::Minted);
  }
}

// --- attach (completion, UI) ----------------------------------------------------------------------

Roe<void> CallHopPath::Admits(const LiveSeatAttach& at) {
  const auto seat_ports = seat_.Get();
  const auto arming_ports = arming_.Get();
  const std::string& call_id = call_id_;
  if (seat_ports->IsBound() && !seat_ports->allows_path_op(seat_ports->acquire(call_id))) {
    log().info << "AttachLocalToSfu aborted (seat token rejected) call_id=" << pp::logging::LogId(call_id);
    return Error("media seat token rejected for hop path");
  }
  // V048: hop arming is authority — never StartDuplex when Direct*. (A Leave stops the relay path: its stop count
  // fences the attach off in the commit.)
  if (arming_ports->IsBound() && arming_ports->hop_ops_allowed && !arming_ports->hop_ops_allowed()) {
    log().info << "AttachLocalToSfu aborted (hop not armed) call_id=" << pp::logging::LogId(call_id)
               << " arming=" << (arming_ports->arming_debug_name ? arming_ports->arming_debug_name() : "?");
    return Error("attach aborted");
  }
  // After AcceptAndAttach succeeded, finish StartDuplex whenever this call is still the active
  // topology call. flight generation stampede (duplicate CallSfuAttach / SoftMigrate) must not
  // abort duplex — dogfood: caller Connected, guest stuck "looking for another media path".
  if (!IsActiveCallForTopology(call_id)) {
    log().info << "AttachLocalToSfu aborted before StartDuplex (call inactive) call_id=" << pp::logging::LogId(call_id)
               << " gen_want=" << at.gen_at_start << " gen_have=" << path_.Generation();
    return Error("attach aborted");
  }
  return {};
}

// --- What live's relay path asks of the call (ILiveRelayPathHost) ----------------------------------------------------

mesh::MediaRelayAttachRequest CallHopPath::SeatRequest(const LiveSeatNotice& target) {
  CallSfuAttachDetail attach;
  attach.hop_peer_id = target.relay_peer_id;
  attach.hop_multiaddr = target.relay_addr;
  return MakeRelayAttachRequest(call_id_, attach);
}

std::string CallHopPath::RelayAddr(const std::string& relay) {
  return ranking_.HopMultiaddr(relay);
}

bool CallHopPath::MayHostSeats() {
  return relay_deps_.prefer_local_as_hop;
}

int64_t CallHopPath::OwnRelayUpBps() {
  bool video_allowed = false;
  if (auto session = sessions_.LoadSession(call_id_); session && session->has_value()) {
    video_allowed = (*session)->video_allowed;
  }
  return LiveAdaptation::QuoteWantUpBps(video_allowed);
}

uint32_t CallHopPath::LocalStream() {
  return PublisherStreamIdForLocal();
}

void CallHopPath::OnSeatAnswered(const LiveSeatAttach& at, const int64_t up_bps) {
  // And a rotation that arrived while attaching (the ring holds the epoch it started with).
  InstallMediaKey(call_id_, CallMediaKeyOrigin::Taken);
  // Whoever is on the hop can say so: an invite this device sends (a mid-call add, an answer to a
  // join request — V053) names the hop the call is on, not only the picker's.
  if (!at.target.relay_peer_id.empty()) {
    notes_.NoteCallHop(call_id_, at.target.relay_peer_id);
  }
  path_.SetQuotedUpBps(up_bps);
  // One input for every adaptation: the call's video permission, the mute and the relay's pressure too.
  RefreshAdaptation(call_id_);
  channel_->SetLocalStreamId(PublisherStreamIdForLocal());
  reports_.Emit(hop_report::MediaAttempted{call_id_});
  if (CallMedia* call_media = host_.call_media ? host_.call_media(call_id_) : nullptr) {
    call_media->HoldSeatForHop();
  }
}

bool CallHopPath::HoldsMedia() {
  return host_.call_media && host_.call_media(call_id_) != nullptr;
}

Roe<void> CallHopPath::StartEngine(MediaPacketSendFn send) {
  // Takes the seat's hold for this call, starts (or send-swaps) the engine, marks the seat on Hop.
  CallMedia* call_media = host_.call_media ? host_.call_media(call_id_) : nullptr;
  return call_media ? call_media->StartEngine(CallMediaPath::Hop, std::move(send))
                    : Roe<void>(Error("no live call for media " + call_id_));
}

void CallHopPath::StopEngine(const char* why) {
  if (CallMedia* call_media = host_.call_media ? host_.call_media(call_id_) : nullptr) {
    call_media->StopEngine(why);
  }
}

bool CallHopPath::SessionActive() {
  return IsActiveCallForTopology(call_id_);
}

void CallHopPath::RefreshAdaptation() {
  RefreshAdaptation(call_id_);
}

void CallHopPath::OnSeatLive(const LiveSeatAttach& at, const bool fresh) {
  CloseOpenReport("seated");
  StepPath(LivePathEvent::Seated, call_id_); // reports Live
  if (fresh) {
    ReleaseDirectAfterHopAttach(at);
  } else {
    // Do not ReleaseDirect / DirectConnected again — duplicate completes flash chrome.
    reports_.Emit(hop_report::Activity{call_id_, {}});
  }
}

void CallHopPath::OnReattaching(const int attempt) {
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.reconnecting")});
  if (attempt == 1) {
    // The hop path is down: the call is no longer live (it read Connected while nothing flowed).
    // Recovery() (Reattaching, then HopLost) keeps the Reconnecting line up until a reattach succeeds.
    StepPath(LivePathEvent::SeatLost, call_id_, /*report_keep=*/true);
    // S5e 6d: the seat lost and every clock paused, nobody would take an owner that died with its relay as gone.
    // Nothing heard from the owner for V067's gone window, and no newer word from it: the owner is probed (an owner
    // alive re-picks within seconds, its numbered notice long before this). The window counts from the owner's last
    // frame, not from the loss: a relay that died is found lost only once its transport gives up (25 s in the comms
    // lab's C8), and the owner has been silent since it died.
    seat_lost_version_ = group_relay_.version;
    seat_lost_owner_ = GroupOwnerOf(call_id_);
    const int64_t gone_ms = session_.Liveness().Windows().gone_ms;
    int64_t wait_ms = gone_ms;
    const uint32_t owner_stream = seat_lost_owner_.empty() ? 0 : session_.StreamIdOf(seat_lost_owner_);
    if (const auto& channel = session_.FrameChannel(); channel && owner_stream != 0) {
      if (const int64_t last = channel->LastFreshFrameMs(owner_stream); last > 0) {
        wait_ms = std::clamp<int64_t>(gone_ms - (clock_.NowMs() - last), 0, gone_ms);
      }
    }
    outbox_.Cancel(seat_lost_timer_);
    seat_lost_timer_ =
        outbox_.After(std::chrono::milliseconds(wait_ms), hop_path_event::SeatLostLong{++seat_lost_armed_});
  }
}

void CallHopPath::OnSeatLostLong(const hop_path_event::SeatLostLong& due) {
  if (due.armed != seat_lost_armed_) {
    return; // a later loss's, or cancelled
  }
  seat_lost_timer_ = 0;
  auto local = host_.local_account_identity();
  const std::string owner = GroupOwnerOf(call_id_);
  if (!session_.Path().Recovering(LiveSessionPath::Why::SeatLost) || !local || owner.empty() || owner == *local ||
      owner != seat_lost_owner_ || group_relay_.version != seat_lost_version_ || !host_.reach_peer) {
    return; // back on a seat, our own relay to re-pick, or the owner spoke (or changed) since
  }
  // Probe before judging: is it the owner, or us? The owner is taken as gone only when its device cannot be reached
  // while another member's can (our own network down, or only our relay link: nobody is judged).
  std::string other;
  if (auto joined = JoinedRemoteIdentities(call_id_, *local); !joined.empty()) {
    for (const std::string& who : joined) {
      if (who != owner) {
        other = who;
        break;
      }
    }
  }
  if (other.empty()) {
    log().info << "the seat is lost long and no other member to tell the owner's absence from ours call_id="
               << pp::logging::LogId(call_id_);
    return;
  }
  log().info << "the seat is lost long: probing the owner and another member owner=" << pp::logging::LogId(owner)
             << " other=" << pp::logging::LogId(other) << " call_id=" << pp::logging::LogId(call_id_);
  probe_owner_.reset();
  probe_other_.reset();
  probe_other_id_ = other;
  const uint64_t round = ++probe_round_;
  for (const std::string& who : {owner, other}) {
    host_.reach_peer(who, [outbox = outbox_, armed = seat_lost_armed_, round, who](const bool reached) {
      outbox.Emit(hop_path_event::PeerProbed{armed, round, who, reached});
    });
  }
  outbox_.Cancel(probe_timer_);
  probe_timer_ =
      outbox_.After(std::chrono::milliseconds(kOwnerProbeBudgetMs), hop_path_event::ProbeDue{seat_lost_armed_, round});
}

void CallHopPath::OnPeerProbed(const hop_path_event::PeerProbed& probed) {
  if (probed.armed != seat_lost_armed_ || probed.round != probe_round_) {
    return; // the seat came back (or the call stopped) since, or a round already judged
  }
  if (probed.identity == seat_lost_owner_) {
    probe_owner_ = probed.reached;
  } else if (probed.identity == probe_other_id_) {
    probe_other_ = probed.reached;
  }
  if (probe_owner_ && probe_other_) {
    JudgeProbes();
  }
}

void CallHopPath::OnProbeDue(const hop_path_event::ProbeDue& due) {
  if (due.armed != seat_lost_armed_ || due.round != probe_round_) {
    return;
  }
  probe_timer_ = 0;
  // Not reached within the budget: unreachable (a live device answers within seconds; a dead one's reach would run on).
  probe_owner_ = probe_owner_.value_or(false);
  probe_other_ = probe_other_.value_or(false);
  JudgeProbes();
}

void CallHopPath::JudgeProbes() {
  ++probe_round_; // judged: a late answer of this round changes nothing
  outbox_.Cancel(probe_timer_);
  probe_timer_ = 0;
  const bool owner_gone = !*probe_owner_ && *probe_other_;
  log().info << "probed owner=" << pp::logging::LogId(seat_lost_owner_) << " reached=" << (*probe_owner_ ? 1 : 0)
             << " other=" << pp::logging::LogId(probe_other_id_) << " reached=" << (*probe_other_ ? 1 : 0)
             << " call_id=" << pp::logging::LogId(call_id_);
  if (!owner_gone || !session_.Path().Recovering(LiveSessionPath::Why::SeatLost) ||
      GroupOwnerOf(call_id_) != seat_lost_owner_ || group_relay_.version != seat_lost_version_) {
    // Not the owner's absence (or settled meanwhile): look again after another window while the seat stays lost.
    seat_lost_timer_ = outbox_.After(std::chrono::milliseconds(session_.Liveness().Windows().gone_ms),
                                     hop_path_event::SeatLostLong{seat_lost_armed_});
    return;
  }
  log().warning << "the owner's device is unreachable and another member's is not: taking the owner as gone owner="
                << pp::logging::LogId(seat_lost_owner_) << " call_id=" << pp::logging::LogId(call_id_);
  reports_.Emit(hop_report::ParticipantLost{call_id_, seat_lost_owner_}); // as V067's gone: the hand-over runs
}

void CallHopPath::OnReattached() {
  ++seat_lost_armed_; // the seat is back: the owner is heard again on it
  outbox_.Cancel(seat_lost_timer_);
  outbox_.Cancel(probe_timer_);
  reports_.Emit(hop_report::Activity{call_id_, {}});
  StepPath(LivePathEvent::Seated, call_id_, /*report_keep=*/true);
}

void CallHopPath::OnReattachSlow() {
  // Prefer guest-path copy over "no hop available" (reattach lost duplex, hop may still exist).
  reports_.Emit(WordedError(call_id_, "call.error.hop_unreachable_guest"));
  RepickAfterRelayLost(call_id_); // the owner's: a member keeps re-taking until the owner names another relay
}

void CallHopPath::RepickAfterRelayLost(const std::string& call_id) {
  auto local = host_.local_account_identity();
  const std::string lost = path_.AttachedRelay();
  if (!local || lost.empty() || !relay_deps_.relay || !relay_deps_.dial || !IsStickyInitiator(call_id, *local) ||
      !path_.MayMigrate(LiveMigration::RelayMove)) {
    return;
  }
  log().warning << "the group's relay is lost and its re-takes are spent: the owner picks the next lost=" << lost
                << " call_id=" << pp::logging::LogId(call_id);
  session_.LeaveSeat(); // the steady re-takes stop with the seat
  notes_.NoteCallHop(call_id, {});
  BeginSfuAttachWait(call_id); // a pick that finds none leaves when the wait runs out
  const LiveRelayPath::Take take = path_.BeginTake();
  auto pick = std::make_shared<HopPick>();
  pick->call_id = call_id;
  pick->expected_gen = take.gen;
  pick->local_identity = *local;
  pick->on_done = [this, call_id, take](Roe<void> mig) {
    Defer([this, call_id, take, mig]() { FinishRelayLostRepick(call_id, take, mig); });
  };
  if (auto session = sessions_.LoadSession(call_id); session && session->has_value()) {
    pick->session = **session;
  }
  std::vector<mesh::MeshHopCandidate> ranked = RankHopsForSoftMigrate(*pick, {});
  ranked.erase(std::remove_if(ranked.begin(), ranked.end(),
                              [&lost](const mesh::MeshHopCandidate& hop) { return hop.peer_id == lost; }),
               ranked.end());
  pick->ranked = std::move(ranked);
  if (pick->ranked.empty()) {
    pick->on_done(UserError(Localized("call.error.no_media_relay_hop")));
    return;
  }
  reports_.Emit(hop_report::Activity{call_id_, Localized("call.status.switching_media_path")});
  reports_.Emit(hop_report::Changed{call_id_});
  pick->failures.reserve(pick->ranked.size());
  TryPickHop(std::move(pick), 0);
}

void CallHopPath::FinishRelayLostRepick(const std::string& call_id, const LiveRelayPath::Take& take,
                                        const Roe<void>& mig) {
  if (!path_.EndTake(take)) {
    return; // superseded, or stopped
  }
  if (!mig) {
    log().warning << "re-pick after the relay was lost failed: " << mig.error().message
                  << " call_id=" << pp::logging::LogId(call_id);
    reports_.Emit(hop_report::Changed{call_id_}); // the attach wait runs out to a leave
    return;
  }
  SyncSfuSubscriptions(call_id);
  reports_.Emit(hop_report::Activity{call_id_, {}});
  reports_.Emit(hop_report::Changed{call_id_});
}

void CallHopPath::InstallCurrentKey() {
  InstallMediaKey(call_id_, CallMediaKeyOrigin::Taken);
}

Error CallHopPath::Failure(const LiveErrorCode code) {
  // Calls' words for live's codes (the one live reports from a seat).
  return code == LiveErrorCode::LocalRelayUnavailable ? UserError(Localized("call.error.local_media_relay_unavailable"))
                                                      : Error(LiveErrorCodeName(code));
}

void CallHopPath::ReleaseDirectFor(const std::string& call_id) {
  // The call runs on the hop now: its coordinator drops the 1:1 transport (seat-checked).
  if (CallMedia* call_media = host_.call_media ? host_.call_media(call_id) : nullptr) {
    call_media->ReleaseDirect();
  }
}

void CallHopPath::HandleMigrateEvent(HopMigrateEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, hop_migrate_event::ReleaseDirectAfterAttach>) {
          ReleaseDirectSettled(e);
        } else if constexpr (std::is_same_v<E, hop_migrate_event::Continue>) {
          steps_.Run(e.id);
        } else {
          static_assert(!sizeof(E), "handle every HopMigrateEvent");
        }
      },
      event);
}

void CallHopPath::ReleaseDirectSettled(const hop_migrate_event::ReleaseDirectAfterAttach& release) {
  if (!path_.Seated() || !engine_->Runs()) {
    return;
  }
  // The guest's hop transport went down since this attach (a reattach is under way, or gave up):
  // the settle of the attach that was lost must not read the call as connected again. The direct
  // transport was released when the attach completed; a reattach that succeeds reports Live.
  if ((path_.OnRemoteSeat() && release.call_id == call_id_) && (path_.AttemptInFlight() || path_.Attempts() > 0)) {
    log().info << "ReleaseDirect settle skipped (hop transport lost) call_id=" << pp::logging::LogId(release.call_id);
    return;
  }
  if (release.self_hop && path_.IsGenerationCurrent(release.migrate_generation)) {
    log().info << "AttachLocalToSfu delayed fan-out CallSfuAttach call_id=" << pp::logging::LogId(release.call_id);
    signals_.Send(
        release.call_id, {},
        LiveSeatNotice{release.fanout.hop_peer_id, release.fanout.hop_multiaddr, release.fanout.publisher_stream_id});
  }
  reports_.Emit(hop_report::Activity{call_id_, {}});
}

void CallHopPath::ReleaseDirectAfterHopAttach(const LiveSeatAttach& at) {
  // Clear Connecting immediately, and again after a settle delay. Do not gate on migrate gen — stampede leaves
  // gen_at_start permanently stale (dogfood UI). The 1:1 leg's media goes at the seat's commit (LS009 change 4: the
  // engine never sends on both); its link stays for the call's control (direct-first beats the inbox) until the call's
  // media stops.
  reports_.Emit(hop_report::Activity{call_id_, {}});
  log().info << "ReleaseDirect at the seat's commit call_id=" << pp::logging::LogId(call_id_);
  ReleaseDirectFor(call_id_);
  CallSfuAttachDetail fanout; // what the attach was told, as fanned out again for a self hop (BuildSfuAttachFanout)
  fanout.call_id = call_id_;
  fanout.hop_peer_id = at.target.relay_peer_id;
  fanout.hop_multiaddr = at.target.relay_addr;
  fanout.publisher_stream_id = at.target.stream_id;
  hop_migrate_event::ReleaseDirectAfterAttach release{call_id_, at.gen_at_start, fanout, at.own_relay};
  if (migrate_outbox_.After(std::chrono::milliseconds(3500), release) == 0) {
    ReleaseDirectSettled(release); // no timer (unbound): settle now
  }
}

} // namespace pp::calls
