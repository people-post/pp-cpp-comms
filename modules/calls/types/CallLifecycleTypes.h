#pragma once

#include "calls/types/Names.h"

/**
 * Call chrome State + media Status enums (V037).
 * Pure types. The State is projected from the call (LiveCall::Phase); the Status is the call's own.
 */

namespace pp::calls {

/** Call chrome / shell State. JoinedLocal / MediaConnecting are Calling-like. */
enum class CallPhase {
  Idle = 0,
  Ringing,
  Accepting,
  OutboundCalling,
  JoinedLocal,
  MediaConnecting,
  InCall,
};

/**
 * Why the call's hop path is being recovered — one reason at a time, highest first. The screen's
 * status line reads it; path decisions keep reading the topology's own state.
 */
enum class CallRecovery {
  None,
  /** A SoftMigrate from the 1:1 path onto a hop is in flight ("Setting up group call…"). */
  Migrating,
  /** The call waits for its hop to attach ("Waiting for media path…"). */
  WaitingForHop,
  /** A guest's lost hop transport: a reattach is in flight. */
  Reattaching,
  /** A guest's lost hop transport: attempts made, none in flight, nothing flows. */
  HopLost,
  /**
   * The hop carries the call, but as many of the others send what no key held here opens as send what one does: this
   * device may be behind the call's key ("Reconnecting…"). The line alone: sending, hearing and every other decision go
   * on as without it.
   */
  BehindKey,
};
/** A recovery is in progress (Migrating / WaitingForHop / Reattaching): not HopLost, BehindKey or None. */
inline bool RecoveryInFlight(const CallRecovery r) {
  return r == CallRecovery::Migrating || r == CallRecovery::WaitingForHop || r == CallRecovery::Reattaching;
}
const char* CallRecoveryName(CallRecovery recovery);

/** Media Status under Calling-like / InCall. Arms at most one planner. */
enum class CallMediaStatus {
  /** No media to show: no call, a ring, or a call still deciding its path. */
  None = 0,
  /** The call's media is being set up (the path's take says what the relay's side is doing). */
  Connecting,
  /** Media flows. */
  Live,
  /**
   * The call's path is recovering (LS009 change 3): its link was lost (k4: the transport's ≤ 30 s window), nothing
   * was ever heard on it (TX-only, escalating onto a circuit), or its relay seat was lost — UI "Reconnecting…", the
   * timer runs on.
   */
  Reconnecting,
};

/** Which path carries a call's media — the call's one value (V055). A group call never goes back to Direct. */
enum class CallMediaPath {
  /** Not decided yet (before a join). */
  Undecided,
  /** 1:1 direct / punched / relayed carrier (Bridge). */
  Direct,
  /** Group, on a hop / media_relay (Topology). */
  Hop,
};

enum class CallArmedPlanner {
  None = 0,
  Lifecycle,
  Bridge,
  Topology,
};

/**
 * What the UI does to the shown call (V037): the ring it saw or lost, and the user's clicks. The device
 * shows a projection of its calls (LiveCalls) — these only drive the calls; the media path reports to
 * them itself.
 */
enum class CallLifecycleEvent {
  InviteSeen = 0,
  InviteCleared,
  AcceptClicked,
  DeclineClicked,
  LeaveClicked,
};

const char* CallPhaseName(CallPhase phase);
const char* CallMediaStatusName(CallMediaStatus status);
const char* CallArmedPlannerName(CallArmedPlanner planner);
const char* CallMediaPathName(CallMediaPath path);

} // namespace pp::calls
