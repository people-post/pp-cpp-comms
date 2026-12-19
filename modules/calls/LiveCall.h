#pragma once

#include "calls/types/CallLifecycleTypes.h"
#include "calls/CallMediaError.h"
#include "calls/CallMediaStatusLogic.h"
#include "calls/CallTypes.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** How this device came into the call. */
enum class LiveCallOrigin { Placed, Invited };

/**
 * Call-level state. How the media is doing (connecting / live) is not a call state. A 1:1 call whose media fails for
 * good ends (MediaUnavailable, its failure as the end record: LS009 change 1); a group call's failed leg waits for
 * its relay.
 */
enum class LiveCallState {
  /** Placed; nobody has joined yet. */
  Calling,
  /** Invited; not answered. */
  Ringing,
  /** Accept in flight. */
  Accepting,
  /** In the call. */
  Joined,
  /** Closed (see LiveCallEndReason). */
  Ended,
};

/** Why a call ended on this device — set by the path that ended it, never inferred later. */
enum class LiveCallEndReason {
  None,
  /** This side left (hang up). */
  LocalLeave,
  /** The peer left or ended the call (1:1, or the last other participant of a group). */
  RemoteEnded,
  /** This side declined the invite. */
  Declined,
  /** The only invitee declined our call. */
  DeclinedByPeer,
  /** The invite expired unanswered here. */
  Expired,
  /** Our outbound call was never answered. */
  Unanswered,
  /** Accepting another call ended this one. */
  Superseded,
  /** Placing it failed part-way (e.g. the invite could not be sent). */
  StartFailed,
  /** No media path could be kept (e.g. the group hop never attached). */
  MediaUnavailable,
  /** The app is shutting down. */
  Shutdown,
  /** Left over from before a restart. */
  Orphaned,
  /** Both called each other at once: this call gave way to the other one (no history entry). */
  Merged,
  /** Another of our devices took (or declined) this incoming call: it stops ringing here (no history). */
  AnsweredElsewhere,
  /** Cut off, this device's part ends to take the call again at once (V067 8; no history, nothing sent). */
  Rejoining,
};

/** How a call's media is doing (V037 Status) and what it has reached — per call. */
struct LiveCallMediaProgress {
  /** Our accept landed, or our placed call started: its media is being set up (a ring is not). */
  bool setting_up = false;
  /** The session's path as its paths last reported it: the Status is its projection (LS009 5c). */
  LiveSessionPath session_path;
  /** Media went live: the call shows InCall. */
  bool reached_live = false;
  /**
   * When the call's media first went live (util::MonotonicNowMs; 0: never). Kept through a failure, a reconnect
   * and a path change: the call timer counts the call, and "was connected" reads it.
   */
  int64_t live_since_ms = 0;
  /** Which path carries the call: decided at the join, Hop for good once the hop has it. */
  CallMediaPath path = CallMediaPath::Undecided;
  /** A media path was started for the call in this process. */
  bool media_attempted = false;
};

const char* LiveCallStateName(LiveCallState state);
const char* LiveCallEndReasonName(LiveCallEndReason reason);
/** How a call went for its summary, from the starter's side: completed when someone answered, else by why it ended. */
CallOutcome SummaryOutcome(bool answered, LiveCallEndReason reason);

/**
 * How a call's media failed for good, kept as its end record (LS009 change 1): a 1:1 call that cannot connect, or that
 * loses its media, ends with MediaUnavailable and this. The kind says which page the screen keeps; the hints, what may
 * help.
 */
struct LiveCallFailure {
  CallMediaErrorKind kind = CallMediaErrorKind::Other;
  /** No microphone was capturing when the connect timed out. */
  bool missing_mic = false;
  /** The relay seed the call parked on could not be reached (a VPN or a firewall in the way). */
  bool seed_unreachable = false;

  bool operator==(const LiveCallFailure&) const = default;
};

/**
 * One call as it lives on this device, from admission to close — the in-process counterpart of the
 * stored CallSession row. Persisted facts (epoch, key id, hints, participant rows) stay in the store;
 * this holds the runtime facts other parts used to keep their own copies of. Calls owner only.
 */
class LiveCall {
public:
  const std::string& Id() const { return call_id_; }
  /** Distinguishes a re-admitted call id; stale async work compares it. */
  uint64_t Instance() const { return instance_; }
  LiveCallOrigin Origin() const { return origin_; }
  LiveCallState State() const { return state_; }
  LiveCallEndReason EndReason() const { return end_reason_; }
  /** The state it was in when it closed (e.g. Ringing: a call this side never took). */
  LiveCallState StateAtClose() const { return state_at_close_; }
  /**
   * The peer ended (or declined) a call this side had placed or was in — news for the user.
   * Not a ring the caller withdrew or that expired.
   */
  bool EndedByPeer() const;
  bool IsOpen() const { return state_ != LiveCallState::Ended; }
  /**
   * This end is leaving: the person hung up and the leave follows (the media may stop first). The call owns its
   * ending from here: its media's stop is the call's end (the peer hears `bye`), no path starts again, and what its
   * paths report is not news — a path lost under a leaving call shows nothing (never Reconnecting).
   */
  bool IsLeaving() const { return leaving_; }
  /** Its media failed for good (its end record once it ended with MediaUnavailable); none: it did not. */
  const std::optional<LiveCallFailure>& Failure() const { return failure_; }
  /** Remote roster identities in the call (account:…); a 1:1 call has one. */
  const std::vector<std::string>& Peers() const { return peers_; }
  std::optional<std::string> SolePeer() const;
  const LiveCallMediaProgress& MediaProgress() const { return progress_; }
  /** What its media shows (a projection: CallMediaStatusOf). */
  CallMediaStatus MediaStatus() const;
  /** What a connecting call is doing on the relay's side, for the screen's words (CallMediaTakeOf). */
  LiveSessionPath::Take MediaTake() const;
  /** What the call's media is busy with, for the in-call chrome ("Switching media path…"); empty: nothing. */
  const std::string& Activity() const { return activity_; }
  /**
   * What the call shows as (V037 State): Ringing / Accepting as its call state; a placed call nobody
   * answered yet is OutboundCalling; once in the call its media decides — InCall (live), MediaConnecting,
   * else JoinedLocal. Ended: Idle.
   */
  CallPhase Phase() const;

private:
  friend class LiveCalls;

  std::string call_id_;
  uint64_t instance_ = 0;
  LiveCallOrigin origin_ = LiveCallOrigin::Placed;
  LiveCallState state_ = LiveCallState::Calling;
  LiveCallEndReason end_reason_ = LiveCallEndReason::None;
  LiveCallState state_at_close_ = LiveCallState::Ended;
  bool leaving_ = false;
  std::vector<std::string> peers_;
  LiveCallMediaProgress progress_;
  std::string activity_;
  std::optional<LiveCallFailure> failure_;
};

/**
 * The calls this device has: at most one Calling / Accepting / Joined (the active call) and any
 * number Ringing. Only these operations change a LiveCall. Ended calls stay findable (their end
 * reason) until the same id is admitted again or a newer ending pushes them out. Calls owner only.
 * A call's media (engine and seat use) is the feature's (LiveCallMedia), keyed by call and instance.
 */
class LiveCalls {
public:
  LiveCall* Find(const std::string& call_id);
  const LiveCall* Find(const std::string& call_id) const;
  /** The one Calling / Accepting / Joined call, if any. */
  LiveCall* Active();
  const LiveCall* Active() const;
  std::vector<const LiveCall*> Ringing() const;
  /** The ring this device shows: the newest call still Ringing or being accepted; null if none. */
  const LiveCall* TheRing() const;
  /** The most recently closed call, if any is still kept. */
  const LiveCall* LastEnded() const;
  /** The most recent call the peer ended or declined (news for the user) — later local closes keep it. */
  const LiveCall* LastEndedByPeer() const;
  /** The most recent call that ended on a media failure (its end record: the failed page) — later closes keep it. */
  const LiveCall* LastFailed() const;
  /** The call this device shows: the active call, else the ring; null when idle. */
  const LiveCall* Shown() const;
  /** The call being accepted, if any. */
  std::string AcceptingCallId() const;
  /** True when a call other than `call_id` is active (Calling / Accepting / Joined). */
  bool HasOtherActive(const std::string& call_id) const;

  // --- What the device shows (V037 State + Status), projected from the calls ---------------------
  /** The shown call's phase; Idle when none. */
  CallPhase Phase() const;
  /** A call's media Status (empty `call_id`: the active call); None when there is no such open call. */
  CallMediaStatus Status(const std::string& call_id = {}) const;
  /** What a connecting call does on the relay's side (empty `call_id`: the active call), for the screen's words. */
  LiveSessionPath::Take Take(const std::string& call_id = {}) const;
  /** The planner the call's pick arms. */
  CallArmedPlanner ArmedPlanner(const std::string& call_id = {}) const;
  /** Which path carries the call's media (empty `call_id`: the active call). */
  CallMediaPath Path(const std::string& call_id = {}) const;
  /** The 1:1 path may start / run for the call. */
  bool AllowsDirectPath(const std::string& call_id = {}) const;
  /** The group path may attach / migrate / run for the call. */
  bool AllowsHopPath(const std::string& call_id = {}) const;
  /** A SoftMigrate may arm from the active call's Status. */
  bool SoftMigrateMayArm() const;
  /** Runs after anything that can change what the device shows (phase, Status, the shown call). */
  void SetOnChanged(std::function<void()> fn) { on_changed_ = std::move(fn); }

  // --- A call's media progress (empty `call_id`: the active call) -------------------------------
  /** The path decided for the call (its join). Hop stays: a group call never goes back to Direct. */
  void NotePath(const std::string& call_id, CallMediaPath path);
  /** A media path started for the call (any state but unknown). */
  void NoteMediaAttempted(const std::string& call_id);
  bool MediaAttempted(const std::string& call_id) const;
  /**
   * The call's session's path moved (either path reports each step): the Status follows (CallMediaStatusOf); the
   * relay having the call puts it on the hop for good; media flowing marks the call live.
   */
  void NoteSessionPath(const std::string& call_id, const LiveSessionPath& path);
  /** The 1:1 path asks to be picked for a call not decided yet (set-up phases only). */
  void RequestDirectArming(const std::string& call_id);
  /** Our placed call starts deciding its path (unless a path already runs). */
  void NoteOutboundStarted(const std::string& call_id);
  /** The media connected (1:1 connect, or a live hop). */
  void NoteMediaConnected(const std::string& call_id);
  /** The 1:1 stream ended because the call is moving onto the hop, which is not attached yet: the hop has it. */
  void NoteDirectHandedToHop(const std::string& call_id);
  /**
   * The call's media failed for good (LS009 change 1): `failure` is kept as its end record; the caller ends the call
   * (MediaUnavailable). K014's drop is a failure of kind Dropped, never a connect failure.
   */
  void NoteMediaFailure(const std::string& call_id, const LiveCallFailure& failure);
  /** The call's media activity line (empty clears it). */
  void NoteActivity(const std::string& call_id, std::string text);

  /** This side placed the call. */
  LiveCall& AdmitPlaced(const std::string& call_id, const std::vector<std::string>& peers);
  /** An invite arrived. A redelivered invite for a call still open here changes nothing. */
  LiveCall& AdmitInvited(const std::string& call_id, const std::vector<std::string>& peers);
  /** Accept clicked (Ringing → Accepting). */
  void MarkAccepting(const std::string& call_id);
  /** The accept did not go through (Accepting → Ringing). */
  void MarkAcceptFailed(const std::string& call_id);
  /** This side is in the call: our accept landed, or a peer accepted our call. */
  void MarkJoined(const std::string& call_id);
  void AddPeer(const std::string& call_id, const std::string& identity);
  void RemovePeer(const std::string& call_id, const std::string& identity);
  /** This end starts leaving an open call (LiveCall::IsLeaving); its Close follows. */
  void MarkLeaving(const std::string& call_id);
  /** Every end path. The first reason sticks; closing an unknown or ended call is a no-op. */
  void Close(const std::string& call_id, LiveCallEndReason reason);

private:
  LiveCall& Admit(const std::string& call_id, LiveCallOrigin origin, LiveCallState state,
                  const std::vector<std::string>& peers);
  /** A second open non-ringing call means a path skipped the one-active-call rule (step 3 enforces it). */
  void WarnIfSecondActive(const std::string& call_id) const;
  void PruneEnded();
  LiveCall* Resolve(const std::string& call_id);
  const LiveCall* Resolve(const std::string& call_id) const;
  /** The call's media starts being set up (once): the planner it arms is the lifecycle's until a path is picked. */
  void StartSettingUp(LiveCall& call, const char* reason);
  void Changed() const;

  std::map<std::string, LiveCall> calls_;
  std::string last_ended_by_peer_;
  std::string last_failed_;
  std::function<void()> on_changed_;
  std::vector<std::string> ended_order_;
  uint64_t next_instance_ = 1;
};

} // namespace pp::calls
