#pragma once

#include "live/hub/LivePairEvents.h"
#include "live/hub/LivePairPath.h"
#include "live/hub/LiveRelayPath.h"
#include "live/hub/LiveRelaySeat.h"
#include "live/types/ILiveTransport.h"
#include "mesh/reach/PeerReachCoordinator.h"
#include "calls/CallTypes.h"
#include "live/LiveSignal.h"
#include "live/LiveSessionPath.h"
#include "calls/CallMediaError.h"
#include "calls/LiveCall.h"
#include "live/hub/LiveDoorway.h"
#include "live/hub/LiveInboundReply.h"
#include "common/runtime/OwnerSteps.h"

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** What the calls' parts (CallDevice's subtree) report through the calls owner's queue. */
namespace session_event {

/** Our accept landed: kick the answerer's 1:1 start once more (the first kick can precede its arming). */
struct AnswererKickRetry {
  std::string call_id;
};
/**
 * A 1:1 call whose media failed for good ends (LS009 change 1, MediaUnavailable) — as the next event, never inside
 * the path's report that said so.
 */
struct EndOnMediaFailure {
  std::string call_id;
};

} // namespace session_event

/** The session workflow's own events. */
namespace workflow_event {

/** After our accept reported: roster to the inviter and the rest, prefetch the inviter's reach. */
struct RosterAfterAccept {
  std::string call_id;
  std::string inviter;
  std::string local_identity;
  /** The workflow's follow-up epoch when reported (dropped once its follow-ups were cleared). */
  uint64_t epoch = 0;
};
/** After a peer's accept started media: roster fan-out, prefetch the peer's reach. */
struct RosterAfterRemoteAccept {
  std::string call_id;
  std::string peer;
  std::string local_identity;
  uint64_t epoch = 0;
};
/** K014: the grace after `peer`'s call-media bye ended — its call_leave should have come by now. */
struct PeerByeGraceOver {
  std::string call_id;
  std::string peer;
  uint64_t epoch = 0;
  /** Names the bye: a leave or a rejoin of `peer` since then settles it, and this grace does nothing. */
  uint64_t bye = 0;
};

/** V070: renew the caller's circuit park while its 1:1 call rings (its parked relays go at the ring's end). */
struct RingParkRenew {
  std::string call_id;
  uint64_t epoch = 0;
};

} // namespace workflow_event

using WorkflowEvent = std::variant<workflow_event::RosterAfterAccept, workflow_event::RosterAfterRemoteAccept,
                                   workflow_event::PeerByeGraceOver, workflow_event::RingParkRenew>;

/** What the session workflow tells the device (V057 2): events on the calls owner's queue. */
namespace workflow_report {

/** What the device shows about the calls may have changed (the ring / call chrome refreshes). */
struct Changed {};
/** A one-shot notice for the screen ("That call has ended"). */
struct Notice {
  std::string message;
  /** The locale key `message` was worded from (the notice layer says Tr(key)). */
  std::string key;
};
/** A group call someone else started rang here and ended unanswered and undeclined: the chat counts it as unread. */
struct MissedGroupCall {
  std::string thread_id;
  bool video = false;
};
/** A push woke us for a call: fetch the relay inbox now. */
struct InboxSyncFromWake {};

} // namespace workflow_report

using WorkflowReport = std::variant<workflow_report::Changed, workflow_report::Notice,
                                    workflow_report::InboxSyncFromWake, workflow_report::MissedGroupCall>;

/** The group path's move-to-hop / attach flows' events (V050 group hop flows). */
namespace hop_migrate_event {

/** After a hop attach settled: drop the 1:1 path (and, for a self hop, fan out once more). */
struct ReleaseDirectAfterAttach {
  std::string call_id;
  uint64_t migrate_generation = 0;
  CallSfuAttachDetail fanout;
  bool self_hop = false;
};
/** A stored step's turn (a deferred step, or the circuit reach answered for a picked hop). */
struct Continue {
  uint64_t id = 0;
};
} // namespace hop_migrate_event

using HopMigrateEvent = std::variant<hop_migrate_event::ReleaseDirectAfterAttach, hop_migrate_event::Continue>;

/** V050 hop planning's own events. */
namespace planning_event {

/** A hop quote probe answered (from a worker / I/O); `round` names the invite's probe round. */
struct ProbeAnswered {
  std::string call_id;
  uint64_t round = 0;
  std::string hop_peer_id;
  bool ok = false;
  std::string error;
};

} // namespace planning_event

using PlanningEvent = std::variant<planning_event::ProbeAnswered>;

/** The topology controller's own events. */
namespace hop_path_event {

/** No hop every participant reaches: refuse the guest (never on the receive path that found it). */
struct RefuseGuest {
  std::string call_id;
  std::string guest_identity;
  /** The guest's report (CallSfuAttachFailed's `report_id`) the refusal answers; empty for a refusal at join. */
  std::string in_reply_to;
};
/** A stored step's turn (a hop flow finished: its finish step runs as the next event). */
struct Continue {
  uint64_t id = 0;
};
/** The seat has been lost for the gone window (S5e 6d): the owner may have died with it. `armed`: this loss's. */
struct SeatLostLong {
  uint64_t armed = 0;
};
/** A probe of `identity`'s device answered (S5e 6d), for the loss `armed` and its probe `round`. */
struct PeerProbed {
  uint64_t armed = 0;
  uint64_t round = 0;
  std::string identity;
  bool reached = false;
};
/** A probe round's budget ran out (kOwnerProbeBudgetMs): a device not reached by then counts as unreachable. */
struct ProbeDue {
  uint64_t armed = 0;
  uint64_t round = 0;
};

} // namespace hop_path_event

/** The relay seat's own events (an attach's answer, the transport lost) come first: the seat takes them back. */
using HopPathEvent =
    std::variant<LiveRelaySeatEvent, LiveRelayPathEvent, hop_path_event::RefuseGuest, hop_path_event::Continue,
                 hop_path_event::SeatLostLong, hop_path_event::PeerProbed, hop_path_event::ProbeDue, HopMigrateEvent>;

/** The 1:1 path's (CallDirectPath) own events. */
/** What the 1:1 connect sequence (`LivePairPath`) reports to itself. */

namespace direct_event {

/** ~1 s connect-health tick while the 1:1 path connects / runs (re-armed by its handler). */
struct HealthTick {};
/** Circuit reservation renewal tick (re-armed by its handler). */
struct ReserveRenewTick {};
/** The grace for the peer's in-progress hello ended. */
struct RecoveryGraceOver {
  std::string call_id;
  std::string error;
  uint64_t epoch = 0; // the path's epoch it was issued under
};
/** A bundle connected (transport I/O). */
struct BundleConnected {
  std::string call_id;
  std::string label;
};
/** A bundle failed (transport I/O). */
struct BundleFailed {
  std::string call_id;
  std::string reason;
  LiveTransportErr code = LiveTransportErr::Generic;
};
/** k4: the call lost its last path (transport I/O). */
struct PathLost {
  std::string call_id;
};
/** K014: the peer ended the call — call-media `bye` (transport I/O). */
struct PeerEnded {
  std::string call_id;
};
/** k3: the transport moved the call to another path (transport I/O). */
struct PathChanged {
  std::string call_id;
  LiveLinkKind kind = LiveLinkKind::Unknown;
};
/** TX-only escalate tore the session down: start it again over a circuit. */
struct EscalateRestart {
  std::string call_id;
  std::string peer;
  uint64_t epoch = 0; // the path's epoch it was issued under
};
/** Start the offerer side of `call_id` (after the arming that scheduled it). */
struct StartOfferer {
  std::string call_id;
  std::string peer;
};
/** V070 3: the first frame on an inbound leg opened under the call's key (transport I/O); `peer_id` the leg's. */
struct KeyProven {
  std::string call_id;
  std::string peer_id;
};
/** V070 3: a note from the peer on the leg, opened under the call's key (transport I/O). */
struct NoteIn {
  std::string call_id;
  std::string peer_id;
  std::vector<uint8_t> note;
};
/** 1:1 frames arrive with no stream bound yet (transport I/O): try to bind it from what we know. */
struct RebindInboundStream {
  std::string call_id;
};
/** An event of the connect sequence (the bridge's child). */
struct ForConnect {
  ConnectEvent event;
};
/** A stored step's result arrived (a reach / upgrade / standby / migrate answer). */
struct StepReady {
  OwnerStepReady step;
  uint64_t epoch = 0; // the path's epoch the step was stored under
};

} // namespace direct_event

using DirectPathEvent =
    std::variant<direct_event::HealthTick, direct_event::ReserveRenewTick, LivePairPathEvent,
                 direct_event::RecoveryGraceOver, direct_event::BundleConnected, direct_event::BundleFailed,
                 direct_event::PathLost, direct_event::PeerEnded, direct_event::PathChanged,
                 direct_event::EscalateRestart, direct_event::StartOfferer, direct_event::RebindInboundStream,
                 direct_event::ForConnect, direct_event::StepReady, direct_event::KeyProven, direct_event::NoteIn>;

/**
 * What the 1:1 path reports to the calls it serves (V055: events up, in its own terms). The calls'
 * owner moves the call's state on them; the path never writes it.
 */
namespace direct_report {

/** The session's path moved (connecting, recovering): the Status follows. */
struct Progress {
  std::string call_id;
  LiveSessionPath path;
};
/** Media flows over the 1:1 path (or over the hop that replaced it). */
struct Connected {
  std::string call_id;
};
/** The 1:1 stream ended because the call moves onto a hop not attached yet (nothing is live). */
struct HandedToHop {
  std::string call_id;
};
/**
 * The 1:1 path failed for good (LS009 change 1): no path could be set up (a connect failure, its timeout), or K014's
 * drop (connected, then its media lost: the reconnect window ran out, the link went). The path has stopped; the device
 * ends a 1:1 call with `failure` as its end record, and a group call waits for its relay.
 */
struct MediaFailed {
  std::string call_id;
  LiveCallFailure failure;
};
/**
 * K014: the peer `peer_identity` ended the call (its call-media `bye`). Not a failure: its call_leave
 * ends the call; if none comes, the bye stands in for it after a grace.
 */
struct PeerEnded {
  std::string call_id;
  std::string peer_identity;
};
/** The path started trying media for the call (connect or failure). */
struct MediaAttempted {
  std::string call_id;
};

/** What the device shows about the call may have changed (the ring / call chrome refreshes). */
struct Changed {
  std::string call_id;
};
/** A media error for the screen to show once; its kind, not its text, says what happened (K014). */
struct MediaError {
  std::string call_id;
  std::string message;
  CallMediaErrorKind kind = CallMediaErrorKind::Other;
  /** Calls' own sentence for it when the path worded it (shown as is); empty: `message` is raw text. */
  std::string user;
};
/** The path waits for the relay's notice: fetch the relay inbox now. */
struct InboxSyncWanted {
  std::string call_id;
};
/**
 * V070 3 (B30 widened): `identity` arrived on the call's path — the first frame on its leg (`peer_id`, not a device of
 * our own account) opened under the call's key. It stands in for a CallAccept not delivered yet.
 */
struct Arrived {
  std::string call_id;
  std::string identity;
  std::string peer_id;
};
/** V070 3: `identity`'s CallAccept came on its leg (a note under the call's key): `detail_json` as the message's. */
struct AcceptOnLeg {
  std::string call_id;
  std::string identity;
  std::string peer_id;
  std::string detail_json;
};

} // namespace direct_report

using DirectReport = std::variant<direct_report::Progress, direct_report::Connected, direct_report::HandedToHop,
                                  direct_report::MediaFailed, direct_report::PeerEnded, direct_report::MediaAttempted,
                                  direct_report::Changed, direct_report::MediaError, direct_report::InboxSyncWanted,
                                  direct_report::Arrived, direct_report::AcceptOnLeg>;

/** What a call's group (hop) path tells the device (V057 2): events on the calls owner's queue. */
namespace hop_report {

/** The session's path moved for the relay (a take, a seat, a loss): the Status follows. */
struct Progress {
  std::string call_id;
  LiveSessionPath path;
};
/** What the device shows about the call may have changed (the ring / call chrome refreshes). */
struct Changed {
  std::string call_id;
};
/** A media error for the screen to show once. */
struct MediaError {
  std::string call_id;
  std::string message;
  /** Calls' own sentence for it when the path worded it (shown as is); empty: `message` is raw text. */
  std::string user;
};
/** The call's media activity line ("Switching media path…"); empty clears it. */
struct Activity {
  std::string call_id;
  std::string text;
};
/** The path started trying media for the call. */
struct MediaAttempted {
  std::string call_id;
};
/** A guest waits for CallSfuAttach: fetch the relay inbox now. */
struct InboxSyncWanted {
  std::string call_id;
};
/** The path cannot keep the call (no hop everyone reaches, an owner gone): leave it. */
struct LeaveWanted {
  std::string call_id;
};
/** V067: nothing came from `identity` for the gone window: take them as gone, as their leave would. */
struct ParticipantLost {
  std::string call_id;
  std::string identity;
};
/** MC003 5: `identity`'s own frames open under the call's key, while this device does not have them joined. */
struct PublisherHeard {
  std::string call_id;
  std::string identity;
};
/** V067 8: the call went quiet for this device long enough that the others took it as gone: ask to join again. */
struct RejoinWanted {
  std::string call_id;
};

} // namespace hop_report

using HopReport = std::variant<hop_report::Progress, hop_report::Changed, hop_report::MediaError, hop_report::Activity,
                               hop_report::MediaAttempted, hop_report::InboxSyncWanted, hop_report::LeaveWanted,
                               hop_report::ParticipantLost, hop_report::PublisherHeard, hop_report::RejoinWanted>;

namespace session_event {

/** An event of `call_id`'s 1:1 path `serial` (a path built since, or the call gone, drops it). */
struct ForDirectPath {
  std::string call_id;
  uint64_t serial = 0;
  DirectPathEvent event;
};
/** A report of `call_id`'s 1:1 path `serial` (dropped as above). */
struct FromDirectPath {
  std::string call_id;
  uint64_t serial = 0;
  DirectReport report;
};
/** An event of `call_id`'s group path `serial` (a path built since, or the call gone, drops it). */
struct ForHopPath {
  std::string call_id;
  uint64_t serial = 0;
  HopPathEvent event;
};
/** A report of the group path. */
struct FromHopPath {
  HopReport report;
};
/** An event of `call_id`'s live session, through its outbox (CallMedia's; LS007: what its paths find, up). */
struct ForSession {
  std::string call_id;
  LiveEvent event;
};
/** An event of the device's hop service (planning's probe answers). */
struct ForHopService {
  PlanningEvent event;
};
/** What the session workflow reported. */
struct FromWorkflow {
  WorkflowReport report;
};
/** An event of the inbound doorway `generation` (one built since drops it). */
struct ForDoorway {
  uint64_t generation = 0;
  DoorwayEvent event;
};

} // namespace session_event

using SessionEvent = std::variant<session_event::AnswererKickRetry, session_event::EndOnMediaFailure, WorkflowEvent,
                                  session_event::ForHopPath, session_event::ForDirectPath,
                                  session_event::FromDirectPath, session_event::FromHopPath, session_event::ForDoorway,
                                  session_event::ForHopService, session_event::FromWorkflow, session_event::ForSession>;

} // namespace pp::calls
