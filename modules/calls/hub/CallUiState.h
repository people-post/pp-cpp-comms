#pragma once

#include "calls/types/CallLifecycleTypes.h"
#include "calls/CallMediaError.h"
#include "calls/LiveCall.h"
#include "live/LiveMediaClaim.h"
#include "live/types/LiveHealth.h"
#include "live/hub/LiveSessionView.h"

#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * What the GUI reads about the call stack, published by the calls owner after each of its steps: the GUI never reads
 * owner memory directly.
 */
struct CallUiState {
  // Lifecycle
  CallPhase phase = CallPhase::Idle;
  CallMediaStatus media_status = CallMediaStatus::None;
  /** What a connecting call does on the relay's side (waiting for its relay, a move, an attach): the screen's words. */
  LiveSessionPath::Take media_take = LiveSessionPath::Take::None;
  /** Which path carries the shown call (the call's one value). */
  CallMediaPath media_path = CallMediaPath::Undecided;
  std::string active_call_id;
  /** When the shown call's media first went live, util::MonotonicNowMs (0: never) — the call timer, "was connected". */
  int64_t live_since_ms = 0;
  std::string accepting_call_id;
  std::string last_ring_call_id;
  std::string last_error;
  /** Its locale key when calls worded it (empty: raw text). */
  std::string last_error_key;
  // Session manager / topology / bridge
  /** Why the hop path is being recovered (one reason; CallHopPath::Recovery). */
  CallRecovery recovery = CallRecovery::None;
  /**
   * The call goes on, but this device may be behind its key (CallHopPath::BehindKey): the call's line reads
   * "Reconnecting…" for it. The status, the recovery and the media status do not say it: nothing else goes by it.
   */
  bool behind_key = false;
  std::string media_activity;
  /** Pending media error for the GUI to show once (TakeLastMediaError). */
  std::optional<CallMediaError> last_media_error;
  /** The last call the peer ended or declined while this side had it (TakeRemoteEnd); empty if none. */
  std::string remote_ended_call_id;
  /** That end was the peer declining our call (else it ended the call). */
  bool remote_ended_declined = false;
  /**
   * The last call that ended on a media failure (LS009 change 1: a 1:1 call that could not connect, or dropped), and
   * its end record: the app's failed page (its kind) and hints. Empty id: none kept.
   */
  std::string failed_call_id;
  LiveCallFailure failed_call;
  LiveRelayHealth hop_health;
  std::string media_path_kind;
  LiveLinkCounters media_link;
  /** V053: the active group call this device waits alone in ends for it then, util::MonotonicNowMs (0: not waiting). */
  int64_t alone_until_ms = 0;
  /**
   * The shown call's live session (LS007): each other participant, their stream id, the sender state calls' roster
   * gives them (V060) and whether nothing has come from them for a few seconds (V067: their tiles read
   * "Reconnecting…").
   */
  LiveSessionView session;

  // Stack-level (hub / app reads from UI).
  bool available = false;                  // sessions + lifecycle exist
  const void* sessions_identity = nullptr; // changes when the session manager is rebuilt
  bool want_ephemeral_listen = false;      // mobile listen desire
  bool connect_in_flight = false;          // call-media Connect sequence running

  bool MediaChromeLive() const { return phase == CallPhase::InCall && media_status == CallMediaStatus::Live; }
  bool ShouldSuppressRing(const std::string& call_id) const {
    if (call_id.empty()) {
      return false;
    }
    return (!accepting_call_id.empty() && accepting_call_id == call_id) ||
           (phase == CallPhase::Accepting && active_call_id == call_id);
  }
};

} // namespace pp::calls
