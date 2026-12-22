#include "calls/LiveCall.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "common/LogText.h"

#include <algorithm>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

logging::Logger& LiveCallLog() {
  static logging::Logger logger = logging::getLogger("LiveCall");
  return logger;
}

/** Ended calls kept findable (their end reason) for late readers. */
constexpr size_t kEndedKept = 16;

bool IsActiveState(const LiveCallState state) {
  return state == LiveCallState::Calling || state == LiveCallState::Accepting || state == LiveCallState::Joined;
}

/**
 * Which path the call's pick arms (LS009 change 8): the joined count picks it at the join (two joined: the pair; three
 * or more: the relay), and the relay keeps it once it has the call (V050). The Status the paths report never arms them.
 */
CallArmedPlanner PlannerFor(const CallMediaPath path) {
  switch (path) {
    case CallMediaPath::Undecided:
      return CallArmedPlanner::Lifecycle;
    case CallMediaPath::Direct:
      return CallArmedPlanner::Bridge;
    case CallMediaPath::Hop:
      return CallArmedPlanner::Topology;
  }
  return CallArmedPlanner::None;
}

} // namespace

const char* LiveCallStateName(const LiveCallState state) {
  switch (state) {
    case LiveCallState::Calling:
      return "Calling";
    case LiveCallState::Ringing:
      return "Ringing";
    case LiveCallState::Accepting:
      return "Accepting";
    case LiveCallState::Joined:
      return "Joined";
    case LiveCallState::Ended:
      return "Ended";
  }
  return "?";
}

CallOutcome SummaryOutcome(const bool answered, const LiveCallEndReason reason) {
  if (answered) {
    return CallOutcome::Completed;
  }
  switch (reason) {
    case LiveCallEndReason::DeclinedByPeer:
      return CallOutcome::Declined;
    case LiveCallEndReason::Unanswered:
    case LiveCallEndReason::Expired:
      return CallOutcome::Missed;
    case LiveCallEndReason::LocalLeave:
    case LiveCallEndReason::RemoteEnded:
    case LiveCallEndReason::Superseded:
    case LiveCallEndReason::Declined:
      return CallOutcome::Cancelled;
    case LiveCallEndReason::None:
    case LiveCallEndReason::StartFailed:
    case LiveCallEndReason::MediaUnavailable:
    case LiveCallEndReason::Shutdown:
    case LiveCallEndReason::Orphaned:
    case LiveCallEndReason::Merged:
    case LiveCallEndReason::AnsweredElsewhere:
    case LiveCallEndReason::Rejoining:
      return CallOutcome::Failed;
  }
  return CallOutcome::Failed;
}

const char* LiveCallEndReasonName(const LiveCallEndReason reason) {
  switch (reason) {
    case LiveCallEndReason::None:
      return "None";
    case LiveCallEndReason::LocalLeave:
      return "LocalLeave";
    case LiveCallEndReason::RemoteEnded:
      return "RemoteEnded";
    case LiveCallEndReason::Declined:
      return "Declined";
    case LiveCallEndReason::DeclinedByPeer:
      return "DeclinedByPeer";
    case LiveCallEndReason::Expired:
      return "Expired";
    case LiveCallEndReason::Unanswered:
      return "Unanswered";
    case LiveCallEndReason::Superseded:
      return "Superseded";
    case LiveCallEndReason::StartFailed:
      return "StartFailed";
    case LiveCallEndReason::MediaUnavailable:
      return "MediaUnavailable";
    case LiveCallEndReason::Shutdown:
      return "Shutdown";
    case LiveCallEndReason::Orphaned:
      return "Orphaned";
    case LiveCallEndReason::Merged:
      return "Merged";
    case LiveCallEndReason::AnsweredElsewhere:
      return "AnsweredElsewhere";
    case LiveCallEndReason::Rejoining:
      return "Rejoining";
  }
  return "?";
}

bool LiveCall::EndedByPeer() const {
  return state_ == LiveCallState::Ended && state_at_close_ != LiveCallState::Ringing &&
         (end_reason_ == LiveCallEndReason::RemoteEnded || end_reason_ == LiveCallEndReason::DeclinedByPeer);
}

CallPhase LiveCall::Phase() const {
  switch (state_) {
    case LiveCallState::Ringing:
      return CallPhase::Ringing;
    case LiveCallState::Accepting:
      return CallPhase::Accepting;
    case LiveCallState::Ended:
      return CallPhase::Idle;
    case LiveCallState::Calling:
    case LiveCallState::Joined:
      break;
  }
  if (progress_.reached_live) {
    return CallPhase::InCall;
  }
  if (state_ == LiveCallState::Calling) {
    return CallPhase::OutboundCalling; // nobody answered yet
  }
  const CallMediaStatus status = MediaStatus();
  if (status == CallMediaStatus::Connecting || status == CallMediaStatus::Reconnecting ||
      origin_ == LiveCallOrigin::Placed) {
    return CallPhase::MediaConnecting;
  }
  return CallPhase::JoinedLocal;
}

CallMediaStatus LiveCall::MediaStatus() const {
  return CallMediaStatusOf(CallMediaFacts{progress_.path, progress_.session_path, progress_.reached_live});
}

LiveSessionPath::Take LiveCall::MediaTake() const {
  return CallMediaTakeOf(CallMediaFacts{progress_.path, progress_.session_path, progress_.reached_live});
}

std::optional<std::string> LiveCall::SolePeer() const {
  if (peers_.size() != 1) {
    return std::nullopt;
  }
  return peers_.front();
}

LiveCall* LiveCalls::Find(const std::string& call_id) {
  auto it = calls_.find(call_id);
  return it == calls_.end() ? nullptr : &it->second;
}

const LiveCall* LiveCalls::Find(const std::string& call_id) const {
  auto it = calls_.find(call_id);
  return it == calls_.end() ? nullptr : &it->second;
}

LiveCall* LiveCalls::Active() {
  for (auto& [id, call] : calls_) {
    if (IsActiveState(call.state_)) {
      return &call;
    }
  }
  return nullptr;
}

const LiveCall* LiveCalls::Active() const {
  return const_cast<LiveCalls*>(this)->Active();
}

std::vector<const LiveCall*> LiveCalls::Ringing() const {
  std::vector<const LiveCall*> out;
  for (const auto& [id, call] : calls_) {
    if (call.state_ == LiveCallState::Ringing) {
      out.push_back(&call);
    }
  }
  return out;
}

const LiveCall* LiveCalls::TheRing() const {
  const LiveCall* newest = nullptr;
  for (const auto& [id, call] : calls_) {
    if ((call.state_ == LiveCallState::Ringing || call.state_ == LiveCallState::Accepting) &&
        (!newest || call.instance_ > newest->instance_)) {
      newest = &call;
    }
  }
  return newest;
}

const LiveCall* LiveCalls::LastEnded() const {
  return ended_order_.empty() ? nullptr : Find(ended_order_.back());
}

const LiveCall* LiveCalls::LastEndedByPeer() const {
  const LiveCall* call = last_ended_by_peer_.empty() ? nullptr : Find(last_ended_by_peer_);
  return call && call->EndedByPeer() ? call : nullptr; // re-admitted or pruned: no news
}

const LiveCall* LiveCalls::LastFailed() const {
  const LiveCall* call = last_failed_.empty() ? nullptr : Find(last_failed_);
  return call && !call->IsOpen() && call->Failure() ? call : nullptr; // re-admitted or pruned: none
}

const LiveCall* LiveCalls::Shown() const {
  if (const LiveCall* active = Active()) {
    return active;
  }
  return TheRing();
}

std::string LiveCalls::AcceptingCallId() const {
  for (const auto& [id, call] : calls_) {
    if (call.state_ == LiveCallState::Accepting) {
      return id;
    }
  }
  return {};
}

bool LiveCalls::HasOtherActive(const std::string& call_id) const {
  for (const auto& [id, call] : calls_) {
    if (id != call_id && IsActiveState(call.state_)) {
      return true;
    }
  }
  return false;
}

CallPhase LiveCalls::Phase() const {
  const LiveCall* shown = Shown();
  return shown ? shown->Phase() : CallPhase::Idle;
}

CallMediaStatus LiveCalls::Status(const std::string& call_id) const {
  const LiveCall* call = Resolve(call_id);
  return call ? call->MediaStatus() : CallMediaStatus::None;
}

LiveSessionPath::Take LiveCalls::Take(const std::string& call_id) const {
  const LiveCall* call = Resolve(call_id);
  return call ? call->MediaTake() : LiveSessionPath::Take::None;
}

CallArmedPlanner LiveCalls::ArmedPlanner(const std::string& call_id) const {
  const LiveCall* call = Resolve(call_id);
  if (!call || (!call->progress_.setting_up && call->progress_.path == CallMediaPath::Undecided)) {
    return CallArmedPlanner::None; // not set up (a ring, no call)
  }
  if (call->leaving_) {
    return CallArmedPlanner::None; // being left: no path starts again
  }
  return PlannerFor(call->progress_.path);
}

CallMediaPath LiveCalls::Path(const std::string& call_id) const {
  const LiveCall* call = Resolve(call_id);
  return call ? call->progress_.path : CallMediaPath::Undecided;
}

void LiveCalls::NotePath(const std::string& call_id, const CallMediaPath path) {
  LiveCall* call = Resolve(call_id);
  if (!call || path == CallMediaPath::Undecided || call->progress_.path == path ||
      call->progress_.path == CallMediaPath::Hop) {
    return;
  }
  call->progress_.path = path;
  LiveCallLog().info << "media path call_id=" << pp::logging::LogId(call->call_id_)
                     << " path=" << CallMediaPathName(path);
  Changed();
}

void LiveCalls::NoteMediaAttempted(const std::string& call_id) {
  LiveCall* call = Find(call_id);
  if (!call || call->progress_.media_attempted) {
    return;
  }
  call->progress_.media_attempted = true;
}

void LiveCalls::NoteActivity(const std::string& call_id, std::string text) {
  LiveCall* call = Find(call_id);
  if (!call || call->activity_ == text) {
    return;
  }
  call->activity_ = std::move(text);
  Changed();
}

bool LiveCalls::MediaAttempted(const std::string& call_id) const {
  const LiveCall* call = Find(call_id);
  return call && call->progress_.media_attempted;
}

bool LiveCalls::AllowsDirectPath(const std::string& call_id) const {
  return ArmedPlanner(call_id) == CallArmedPlanner::Bridge;
}

bool LiveCalls::AllowsHopPath(const std::string& call_id) const {
  return ArmedPlanner(call_id) == CallArmedPlanner::Topology;
}

bool LiveCalls::SoftMigrateMayArm() const {
  return ArmedPlanner() != CallArmedPlanner::Topology; // a pair call (or one not decided yet) may move to the relay
}

LiveCall* LiveCalls::Resolve(const std::string& call_id) {
  LiveCall* call = call_id.empty() ? Active() : Find(call_id);
  return call && call->IsOpen() ? call : nullptr;
}

const LiveCall* LiveCalls::Resolve(const std::string& call_id) const {
  return const_cast<LiveCalls*>(this)->Resolve(call_id);
}

void LiveCalls::Changed() const {
  if (on_changed_) {
    on_changed_();
  }
}

void LiveCalls::StartSettingUp(LiveCall& call, const char* reason) {
  if (call.progress_.setting_up) {
    return;
  }
  call.progress_.setting_up = true;
  LiveCallLog().info << "media setting up call_id=" << pp::logging::LogId(call.call_id_)
                     << " reason=" << (reason ? reason : "") << " phase=" << CallPhaseName(call.Phase());
  Changed();
}

void LiveCalls::NoteSessionPath(const std::string& call_id, const LiveSessionPath& path) {
  LiveCall* call = Resolve(call_id);
  if (!call || call->leaving_ || call->progress_.session_path == path) {
    return; // a leaving call's paths are stopping under it: not news
  }
  LiveCallMediaProgress& progress = call->progress_;
  const CallMediaStatus prev = call->MediaStatus();
  const CallPhase prev_phase = call->Phase();
  progress.session_path = path;
  if (path.RelayInPlay() && progress.path != CallMediaPath::Hop) {
    progress.path = CallMediaPath::Hop; // the relay has the call (V050: for good)
  } else if (path.On(LivePathKind::Pair) && path.Is(LiveSessionPath::State::Live) &&
             progress.path == CallMediaPath::Undecided) {
    progress.path = CallMediaPath::Direct; // the pair carries a call not decided yet
  }
  if (path.Is(LiveSessionPath::State::Live)) {
    progress.reached_live = true;
    if (progress.live_since_ms == 0) {
      progress.live_since_ms = util::MonotonicNowMs();
    }
  }
  LiveCallLog().info << "status=" << CallMediaStatusName(prev) << "->" << CallMediaStatusName(call->MediaStatus())
                     << " phase=" << CallPhaseName(prev_phase) << "->" << CallPhaseName(call->Phase())
                     << " path=" << LivePathStateName(path.state) << "/" << LivePathTakeName(path.take)
                     << " call_id=" << pp::logging::LogId(call->call_id_)
                     << " armed=" << CallArmedPlannerName(PlannerFor(progress.path));
  Changed();
}

void LiveCalls::RequestDirectArming(const std::string& call_id) {
  LiveCall* call = Resolve(call_id);
  if (call && call->progress_.path == CallMediaPath::Undecided && ShouldHonorDirectArmingRequest(call->Phase())) {
    call->progress_.path = CallMediaPath::Direct;
    Changed();
  }
}

void LiveCalls::NoteOutboundStarted(const std::string& call_id) {
  // A fast accept can start the 1:1 path before this: never regress a running path to Deciding.
  LiveCall* call = Resolve(call_id);
  if (!call) {
    return;
  }
  StartSettingUp(*call, "OutboundStarted");
}

void LiveCalls::NoteMediaConnected(const std::string& call_id) {
  LiveCall* call = Resolve(call_id);
  if (!call) {
    return;
  }
  // The session's path says what flows (its own report); this marks the call as having been live.
  if (call->progress_.path == CallMediaPath::Undecided) {
    call->progress_.path = CallMediaPath::Direct; // the pair carries a call not decided yet
  }
  call->progress_.reached_live = true;
  if (call->progress_.live_since_ms == 0) {
    call->progress_.live_since_ms = util::MonotonicNowMs();
  }
  Changed();
}

void LiveCalls::NoteDirectHandedToHop(const std::string& call_id) {
  LiveCall* call = Resolve(call_id);
  if (!call) {
    return;
  }
  NotePath(call_id, CallMediaPath::Hop); // the relay has it: waiting for its seat (CallMediaTakeOf)
}

void LiveCalls::NoteMediaFailure(const std::string& call_id, const LiveCallFailure& failure) {
  LiveCall* call = Find(call_id);
  if (!call || !call->IsOpen() || call->leaving_) {
    return; // a call being left ends as left, not as failed
  }
  call->failure_ = failure;
  LiveCallLog().info << "media failed call_id=" << pp::logging::LogId(call_id)
                     << " kind=" << static_cast<int>(failure.kind) << " missing_mic=" << (failure.missing_mic ? 1 : 0)
                     << " seed_unreachable=" << (failure.seed_unreachable ? 1 : 0);
}

LiveCall& LiveCalls::AdmitPlaced(const std::string& call_id, const std::vector<std::string>& peers) {
  return Admit(call_id, LiveCallOrigin::Placed, LiveCallState::Calling, peers);
}

LiveCall& LiveCalls::AdmitInvited(const std::string& call_id, const std::vector<std::string>& peers) {
  if (LiveCall* open = Find(call_id); open && open->IsOpen()) {
    return *open; // redelivered invite
  }
  return Admit(call_id, LiveCallOrigin::Invited, LiveCallState::Ringing, peers);
}

LiveCall& LiveCalls::Admit(const std::string& call_id, const LiveCallOrigin origin, const LiveCallState state,
                           const std::vector<std::string>& peers) {
  if (IsActiveState(state)) {
    WarnIfSecondActive(call_id);
  }
  ended_order_.erase(std::remove(ended_order_.begin(), ended_order_.end(), call_id), ended_order_.end());
  LiveCall& call = calls_[call_id];
  call = LiveCall{};
  call.call_id_ = call_id;
  call.instance_ = next_instance_++;
  call.origin_ = origin;
  call.state_ = state;
  for (const std::string& peer : peers) {
    if (!peer.empty() && std::find(call.peers_.begin(), call.peers_.end(), peer) == call.peers_.end()) {
      call.peers_.push_back(peer);
    }
  }
  LiveCallLog().info << "admit call_id=" << pp::logging::LogId(call_id) << " instance=" << call.instance_
                     << " origin=" << (origin == LiveCallOrigin::Placed ? "placed" : "invited")
                     << " state=" << LiveCallStateName(state) << " peers=" << call.peers_.size();
  Changed();
  return call;
}

void LiveCalls::MarkAccepting(const std::string& call_id) {
  LiveCall* call = Find(call_id);
  if (!call || call->state_ != LiveCallState::Ringing) {
    return;
  }
  WarnIfSecondActive(call_id);
  call->state_ = LiveCallState::Accepting;
  call->progress_ = {};
  LiveCallLog().info << "accepting call_id=" << pp::logging::LogId(call_id);
  Changed();
}

void LiveCalls::MarkAcceptFailed(const std::string& call_id) {
  LiveCall* call = Find(call_id);
  if (!call || call->state_ != LiveCallState::Accepting) {
    return;
  }
  call->state_ = LiveCallState::Ringing;
  LiveCallLog().info << "accept failed, ringing again call_id=" << pp::logging::LogId(call_id);
  Changed();
}

void LiveCalls::MarkJoined(const std::string& call_id) {
  LiveCall* call = Find(call_id);
  if (!call || !call->IsOpen() || call->state_ == LiveCallState::Joined) {
    return;
  }
  if (call->state_ == LiveCallState::Ringing) {
    WarnIfSecondActive(call_id);
  }
  LiveCallLog().info << "joined call_id=" << pp::logging::LogId(call_id) << " from=" << LiveCallStateName(call->state_);
  const bool our_accept = call->origin_ == LiveCallOrigin::Invited;
  call->state_ = LiveCallState::Joined;
  if (our_accept && !call->progress_.setting_up) {
    // Our accept landed: the call decides its path (Direct / Hop) — no planner is armed until it does.
    StartSettingUp(*call, "AcceptJoined");
    return;
  }
  Changed();
}

void LiveCalls::AddPeer(const std::string& call_id, const std::string& identity) {
  LiveCall* call = Find(call_id);
  if (!call || !call->IsOpen() || identity.empty() ||
      std::find(call->peers_.begin(), call->peers_.end(), identity) != call->peers_.end()) {
    return;
  }
  call->peers_.push_back(identity);
}

void LiveCalls::RemovePeer(const std::string& call_id, const std::string& identity) {
  LiveCall* call = Find(call_id);
  if (!call || !call->IsOpen()) {
    return;
  }
  call->peers_.erase(std::remove(call->peers_.begin(), call->peers_.end(), identity), call->peers_.end());
}

void LiveCalls::MarkLeaving(const std::string& call_id) {
  LiveCall* call = Find(call_id);
  if (!call || !call->IsOpen() || call->leaving_) {
    return;
  }
  call->leaving_ = true;
  LiveCallLog().info << "leaving call_id=" << pp::logging::LogId(call_id) << " instance=" << call->instance_
                     << " status=" << CallMediaStatusName(call->MediaStatus());
}

void LiveCalls::Close(const std::string& call_id, const LiveCallEndReason reason) {
  LiveCall* call = Find(call_id);
  if (!call || !call->IsOpen()) {
    return;
  }
  LiveCallLog().info << "close call_id=" << pp::logging::LogId(call_id) << " instance=" << call->instance_
                     << " was=" << LiveCallStateName(call->state_) << " reason=" << LiveCallEndReasonName(reason);
  call->state_at_close_ = call->state_;
  call->state_ = LiveCallState::Ended;
  call->end_reason_ = reason;
  if (call->EndedByPeer()) {
    last_ended_by_peer_ = call_id;
  }
  if (call->failure_) {
    last_failed_ = call_id;
  }
  ended_order_.push_back(call_id);
  PruneEnded();
  Changed();
}

void LiveCalls::WarnIfSecondActive(const std::string& call_id) const {
  for (const auto& [id, call] : calls_) {
    if (id != call_id && IsActiveState(call.state_)) {
      LiveCallLog().warning << "second active call call_id=" << pp::logging::LogId(call_id)
                            << " while call_id=" << pp::logging::LogId(id) << " is " << LiveCallStateName(call.state_);
      return;
    }
  }
}

void LiveCalls::PruneEnded() {
  while (ended_order_.size() > kEndedKept) {
    calls_.erase(ended_order_.front());
    ended_order_.erase(ended_order_.begin());
  }
}

} // namespace pp::calls
