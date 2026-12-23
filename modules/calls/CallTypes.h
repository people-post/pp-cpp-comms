#pragma once

#include "conversation/types/GroupCopyState.h"
#include "conversation/types/LiveInvitePolicy.h"
#include "live/LiveMobility.h"
#include "pricing/types/PricingTypes.h"
#include "mesh/types/AddressDisclosure.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

inline constexpr const char* kCallIdPrefix = "call:";
/**
 * The call's data channel (pp-specs traffic-classes TC009): small messages among a call's participants — chat or
 * reactions in the call, say — each kept for a lifetime and asked for again when lost, handed over as they come.
 */
inline constexpr uint8_t kCallDataChannel = 0;
/** How long a call message is kept for repair when the caller names none. */
inline constexpr uint16_t kCallDataDefaultLifetimeMs = 3000;

/** A call message that came (or, `lost`, one given up: its lifetime passed while missing). */
struct CallDataEvent {
  std::string call_id;
  /** Its sender's identity (empty when the session does not know the stream any more). */
  std::string from_identity;
  uint32_t seq = 0;
  std::vector<uint8_t> message;
  bool lost = false;
};

/** Engineering floor until SFU load proves out (V007). */
inline constexpr size_t kCallEngineeringMaxJoined = 8;
/** Soft protocol max (V007). */
inline constexpr size_t kCallProtocolSoftMaxJoined = 16;
/** Default invite ring TTL. */
inline constexpr int64_t kDefaultCallInviteTtlMs = 60'000;
/** Slack added to relay-age gate (clock granularity / brief queue delay). */
inline constexpr int64_t kCallInviteRelayAgeSlackMs = 5'000;
/**
 * Without relay create/now samples (direct delivery / old servers), allow wire expires_at
 * to be this far past local now before dropping (clock skew). Beyond this, do not re-arm.
 */
inline constexpr int64_t kCallInviteWireSkewSlackMs = 120'000;

enum class CallMediaMode : uint8_t { Voice = 0, Video = 1 };

/** Where a call's new media epoch key came from: this device rotated it, or a peer sent it (V068: who waits to seal). */
enum class CallMediaKeyOrigin : uint8_t { Taken = 0, Minted = 1 };

enum class CallSessionState : uint8_t { Ringing = 0, Active = 1, Ended = 2 };

enum class CallParticipantState : uint8_t {
  Invited = 0,
  Ringing = 1,
  Joined = 2,
  Left = 3,
  Declined = 4,
  Missed = 5,
  /**
   * A guest the owner or an admin took out of this call: refused the call's key (`MayHoldCallKey`) until someone allowed
   * to bring them invites them afresh. Kept on this device: rosters carry it as "left" and never set or lift it.
   */
  Removed = 6,
};

enum class CallControlType {
  CallInvite,
  CallAccept,
  CallDecline,
  CallLeave,
  CallRoster,
  CallMediaKey,
  CallEnded,
  /**
   * One per call, in the call's thread: the history the user reads (outcome, media, duration). A
   * normal chat-stream message — every other type is signaling on the control lane.
   */
  CallSummary,
  /** Soft-migrate onto media_relay hop (a4): hop peer id + stream map hint. */
  CallSfuAttach,
  /** Guest → owner: SFU attach failed; optional preferred durable hops (V029). */
  CallSfuAttachFailed,
  /** Owner → guest: cannot place guest on a shared hop; leave with friendly copy (V029). */
  CallHopRefuse,
  /** Receiver asks publisher for an IDR (V034). */
  CallVideoRefresh,
  /**
   * H011 L3.1c: dialer announces chosen immediate circuit R1 PeerId so answerer can late-reserve.
   */
  CallCircuitR1,
  /**
   * H012 / L3.25d: ACP punch candidates + sync window over call-control when Amp introducer
   * is unavailable (B29).
   */
  CallPunchOffer,
  CallPunchAnswer,
  /**
   * call-path-resilience K005: mid-call caps change (mobility class flipped); until one comes, the caps from
   * invite / accept hold.
   */
  CallCapsUpdate,
  /**
   * V053: someone a group call was offered to (declined, missed, left) asks to join it while it
   * lasts; a participant answers with a fresh CallInvite.
   */
  CallJoinRequest,
  /**
   * To our own other devices — this device took (or declined) an incoming call, so theirs stop ringing.
   * Honoured only from our own account.
   */
  CallAnsweredElsewhere,
  /**
   * H013: the caller stopped trying to reach us for this call's media (its connect gave up), so the
   * answerer stops waiting too and both screens leave "connecting" together. Lost, the answerer waits until its own
   * limit.
   */
  CallConnectGiveUp,
  /**
   * V062: the group's owner or an admin takes a guest out of the group's call; every participant checks it against
   * the group's roster and takes it as the guest's leave (the key rotates without them). Lost, the rotation cuts the
   * guest off anyway.
   */
  CallRemove,
  /**
   * LS009 change 5 (live-sessions S5e step 4): the group's owner (the earliest joined) names the group's relay, by
   * number. A member follows the highest version from the current owner and nothing else. Additive: a released app
   * drops it (no family owns it on its lane) and follows the owner's `call_sfu_attach` as before.
   */
  CallGroupRelay,
};

/** H013: at most this many parked relays in a CallAccept (the caller's StartBridge attempts). */
inline constexpr size_t kCallMaxAdvertisedCircuitRelays = 4;
/** H013: a call's answerer waits this long for the caller's circuit (its CallAccept may cross a slow inbox). */
inline constexpr int64_t kCallAnswererAwaitHoldMs = 60'000;

struct CallParticipantMedia {
  bool audio_muted = false;
  bool video_enabled = false;
  /** The OS took the member's audio (a phone call, Siri, another app's call): back when it ends. */
  bool on_hold = false;
  /** The member's camera is off because their app went to the background: back when it comes to the front. */
  bool video_paused = false;
};

/**
 * V050 planned hop: the media_relay the initiator picked at StartCall from the invite list. Not
 * attached until the third join; carried in CallInvite so invitees can check it while ringing.
 */
struct CallPlannedHop {
  std::string peer_id;
  std::string multiaddr;
};

struct CallSession {
  std::string call_id;
  /** This device's thread for the call (the group's, or the DM with the peer) — local, never on the wire. */
  std::optional<std::string> origin_thread_id;
  /** Who started the call (the local account when we did): the starter writes its summary. */
  std::string initiator_identity;
  std::optional<std::string> origin_group_id;
  CallMediaMode media_mode = CallMediaMode::Voice;
  /** Initiator policy: participants may publish video when true (V035). */
  bool video_allowed = false;
  CallSessionState state = CallSessionState::Ringing;
  int64_t created_at = 0;
  std::optional<int64_t> ended_at;
  uint32_t media_epoch = 1;
  std::string media_key_id;
  std::optional<std::string> sfu_hint;
  /** V050: hop planned from the invite list (not the hop the call is on — that is `sfu_hint`). */
  std::optional<CallPlannedHop> planned_hop;
};

struct CallParticipant {
  std::string call_id;
  std::string identity;
  CallParticipantState state = CallParticipantState::Invited;
  CallParticipantMedia media;
  /**
   * V062: a guest in a group's call (not in the group's roster) — the member who brought them; empty for everyone
   * else. Kept once known: a later write of the row without it leaves it.
   */
  std::string brought_by;
  std::optional<int64_t> joined_at;
  std::optional<int64_t> left_at;
  /**
   * MC007: the identity's count in the call's removed set (odd removed, even readmitted; 0 never), from its first
   * removal on. A store keeps the larger of the stored and the written: a write without it leaves it. The set is rebuilt
   * from the rows; a `Removed` row stored with 0 (a store without the field) counts as 1.
   */
  int64_t removal_n = 0;
};

struct PendingCallInvite {
  std::string call_id;
  std::string inviter_identity;
  std::string invitee_identity;
  CallMediaMode media_mode = CallMediaMode::Voice;
  bool video_allowed = false;
  std::optional<std::string> origin_thread_id;
  std::optional<std::string> origin_group_id;
  std::optional<std::string> sfu_hint;
  std::optional<int64_t> expires_at;
  int64_t created_at = 0;
  /**
   * pending | accepted | accepted_implicit | declined | expired | missed. `accepted_implicit`: the
   * inviter took the answerer's call-media hello as its accept (B30) before the CallAccept arrived.
   */
  std::string status = "pending";
};

struct CallRosterEntry {
  std::string identity;
  CallParticipantState state = CallParticipantState::Joined;
  bool audio_muted = false;
  bool video_enabled = false;
  /** CallParticipantMedia's; on the wire only when set (absent: off). */
  bool on_hold = false;
  bool video_paused = false;
  /** V062: a guest in a group's call — who brought them (on the wire as `guest: true` + `brought_by`, only when set). */
  std::string brought_by;
  /** When the entry joined (sender's clock); sticky SoftMigrate initiator (earliest wins). None until joined. */
  std::optional<int64_t> joined_at;
};

/**
 * Additive peer capability advertisement on call invite/accept (V030).
 * `v` bumps only on semantic break; unknown newer `v` → treat as unusable for hop pick.
 * Missing `caps` on wire → present=false (no capabilities noted); SoftMigrate fail-closed for contacts.
 */
inline constexpr int kCallPeerCapsVersion = 1;

struct CallPeerCaps {
  int v = kCallPeerCapsVersion;
  /** Durable media_relay host (Node + capability + started) — not ephemeral listen-only. */
  bool media_relay = false;
  /** K005: optional `mobility` — no `v` bump; missing / unrecognized reads as Unknown. */
  MobilityClass mobility = MobilityClass::Unknown;
  /** True when the `caps` object was present on wire. */
  bool present = false;
};

/**
 * MC007: one identity's place in a call's removed set: a counter, odd while removed, even once readmitted (0: never
 * removed). A removal moves an even `n` to the next odd, an invite afresh an odd one to the next even; merging keeps the
 * larger.
 */
struct CallRemovalCount {
  std::string identity;
  uint32_t n = 0;
  bool operator==(const CallRemovalCount&) const = default;
};

/** MC007: the removed set as a key, an invite and a roster carry it (`removals`). Additive; absence lifts nothing. */
using CallRemovals = std::vector<CallRemovalCount>;

struct CallInviteDetail {
  std::string call_id;
  std::string inviter_identity;
  std::string invitee_identity;
  CallMediaMode media_mode = CallMediaMode::Voice;
  bool video_allowed = false;
  /** The group the call is in (each side finds its own thread for it); none: a 1:1 call. */
  std::optional<std::string> origin_group_id;
  /**
   * V062: a mid-call invite into a group's call for someone outside the group's roster (`guest: true`), and the
   * member who sent it (`brought_by`, the inviter). Additive; both or neither.
   */
  bool guest = false;
  std::string brought_by;
  /**
   * MC002 1: the caller's copy of the group (a group call's invite to a member; a guest's gets none), which the
   * receiver compares with its own. Additive: released builds ignore it.
   */
  std::optional<GroupCopyState> group_copy;
  std::optional<std::string> sfu_hint;
  /** V050: planned hop (when one is planned). Distinct from `sfu_hint` = the hop in use. */
  std::optional<CallPlannedHop> planned_hop;
  std::optional<int64_t> expires_at;
  /** Full call roster at invite time: joined + ringing + every co-invitee (V050) + this invitee. */
  std::vector<CallRosterEntry> participants;
  /** Optional epoch-1 media key (same fields as CallMediaKey) so Accept need not wait on a second inbox row. */
  uint32_t media_epoch = 1;
  std::string media_key_id;
  /** The key itself (base64): the lane copy it rides is sealed for one device of the invitee's. */
  std::string media_key_b64;
  /**
   * Inviter LAN listen multiaddrs (`/ip4/…/tcp/…/p2p/…`) for answerer reverse-dial when mDNS
   * has not populated the dial registry yet (desktop cross-OS dogfood).
   */
  std::vector<std::string> listen_multiaddrs;
  /**
   * Inviter mesh PeerId (base58). Additive — lets peers map inbound call-media PeerId → relay:
   * without contacts or listen multiaddrs (group members need not be contacts).
   */
  std::string libp2p_peer_id;
  /** Optional capability ads (absent: none). */
  CallPeerCaps caps;
  /**
   * V070: relays the caller holds a circuit reservation on at the invite (mesh PeerIds, at most
   * kCallMaxAdvertisedCircuitRelays) — the callee's dial at its accept tries them first (H013's field, on the invite
   * too). Additive: a released callee ignores it. Relay ids only, never addresses.
   */
  std::vector<std::string> circuit_parked;
  /** MC007: the caller's removed set for the call. */
  CallRemovals removals;
  /**
   * Initiation offer: pp_credit minor units the caller prepared before dial. Missing on wire → 0 (free).
   */
  int64_t offer_amount_minor = 0;
  /** Peer's advertised floor used when preparing the offer (informational). */
  int64_t floor_minor = 0;
  std::string currency = kPaymentCurrencyId;
};

/**
 * A call invite "who can call me" dropped (CallSessionManager): told to this device's UI only, never to the caller. The
 * UI decides what, if anything, to show and record.
 */
struct BlockedCallInvite {
  std::string call_id;
  std::string sender_identity;
  /** The setting that dropped it: Contacts or Nobody. */
  conversation::LiveInvitePolicy policy = conversation::LiveInvitePolicy::Contacts;
  /** Deprecated: use `policy` (calls-through-live CT006). The same setting in the mesh's word; goes in a later release. */
  mesh::InboundAudience audience = mesh::InboundAudience::ContactsOnly;
  /** The invite names a group (origin_group_id): a group's call. */
  bool from_group = false;
  /** Too old to ring had it been allowed (the stale-invite rule the workflow applies). */
  bool expired = false;
  /** When the invite was sent (relay time, else the message's), if known. */
  std::optional<int64_t> created_at_ms;
};

/**
 * Deprecated bridges between the mesh's word for who may call and records' (calls-through-live CT006): they serve the
 * deprecated members only and go with them.
 */
conversation::LiveInvitePolicy LiveInvitePolicyOf(mesh::InboundAudience audience);
mesh::InboundAudience InboundAudienceOf(conversation::LiveInvitePolicy policy);

/**
 * V050 gt4: what an invitee found while ringing, carried in CallAccept (absent: nothing found).
 * `planned_hop_ok` unset = unknown (no plan, or the probe had not finished).
 */
struct CallHopReport {
  std::optional<bool> planned_hop_ok;
  /** Hops (PeerIds) this invitee reached (media_relay quote ok) — the planned one included when ok. */
  std::vector<std::string> reachable_hops;
  /** Hops it tried and could not reach. A hop still being probed is in neither list (unknown). */
  std::vector<std::string> unreachable_hops;
};

struct CallAcceptDetail {
  std::string call_id;
  std::string identity;
  bool audio_muted = false;
  bool video_enabled = false;
  /** Answerer listen multiaddrs so offerer can fallback-dial when inbound never arrives. */
  std::vector<std::string> listen_multiaddrs;
  /** Answerer mesh PeerId (base58); same role as invite.libp2p_peer_id. */
  std::string libp2p_peer_id;
  /** Optional capability ads (absent: none). */
  CallPeerCaps caps;
  /** Recipient charge decision for initiation offer; missing on the wire → waive (the free path). */
  InitiationChargeDecision charge_decision = InitiationChargeDecision::Waive;
  /** Echo of offer amount being waived or taken. */
  int64_t offer_amount_minor = 0;
  /** Callee's answer mode: absent = unchanged (a video answer); false = answered as voice
   *  only — a 1:1 caller narrows the call to voice. Never true on the wire. */
  std::optional<bool> video_allowed;
  /** V050 gt4: planned-hop reachability + reachable hops. */
  CallHopReport hop_report;
  /**
   * H013: relays the answerer holds a circuit reservation on (mesh PeerIds, at most
   * kCallMaxAdvertisedCircuitRelays) — the caller tries them first. Relay ids only, never addresses.
   */
  std::vector<std::string> circuit_parked;
};

struct CallDeclineDetail {
  std::string call_id;
  std::string identity;
};

struct CallLeaveDetail {
  std::string call_id;
  std::string identity;
};

/** LS009 change 5: the group's relay, numbered, from its owner (`call_group_relay`). */
struct CallGroupRelayDetail {
  std::string call_id;
  /** Each move the owner makes, and each hand-over, is one more; a member ignores what is not newer. */
  uint64_t version = 0;
  /** The relay's peer id and the address to take a seat at (as `call_sfu_attach`'s hop). */
  std::string relay;
  std::string relay_multiaddr;
  /** Who announced it: the owner by the rule when it sent it. */
  std::string owner;
};

/** V062: take `identity` (a guest) out of the group's call `call_id`. */
struct CallRemoveDetail {
  std::string call_id;
  std::string identity;
  /** MC007: the removal's number (odd), the remover's; none from an older app (the receiver takes its next odd). */
  std::optional<uint32_t> n;
};

/**
 * V053: the sender asks to join `call_id` again (it was offered to them). The earliest joiner in
 * the call answers (the one that picks the hop) — `any`: everyone in it may (a retry).
 */
struct CallJoinRequestDetail {
  std::string call_id;
  std::string identity;
  bool any = false;
};

struct CallRosterDetail {
  std::string call_id;
  uint32_t media_epoch = 1;
  std::vector<CallRosterEntry> participants;
  /** MC007: the sender's removed set for the call. */
  CallRemovals removals;
};

struct CallMediaKeyDetail {
  std::string call_id;
  uint32_t media_epoch = 1;
  std::string media_key_id;
  /**
   * The key itself (base64). A control-lane message is sealed per device of the peer's, each copy in that device pair's
   * session (or the account copy in the account pair's): the copy is the wrap.
   */
  std::string media_key_b64;
  /** MC007: the sender's removed set for the call: nobody takes the key without the removals it was minted for. */
  CallRemovals removals;
};

struct CallEndedDetail {
  std::string call_id;
  std::optional<int64_t> duration_ms;
};

/** How a call went, from its starter's side (what a summary reports). */
enum class CallOutcome {
  /** Someone joined; the summary carries the duration. */
  Completed,
  /** Rang out unanswered. */
  Missed,
  /** The invitee declined. */
  Declined,
  /** The starter hung up before anyone joined. */
  Cancelled,
  /** It could not be placed or kept (no media, the app quit, a restart). */
  Failed,
};

std::string CallOutcomeToString(CallOutcome outcome);
CallOutcome CallOutcomeFromString(const std::string& value);

struct CallSummaryDetail {
  std::string call_id;
  CallMediaMode media_mode = CallMediaMode::Voice;
  CallOutcome outcome = CallOutcome::Completed;
  std::optional<int64_t> duration_ms;
  /** Group: when this device's talk time began; later writes of the record keep the earliest. */
  std::optional<int64_t> talk_started_at;
  /** A group call (the summary is in the group's thread, kept on the device that wrote it). */
  bool group = false;
  /** Group: the writer started the call (a 1:1 summary is always its starter's). */
  bool started = false;
};

/** a4 soft-migrate onto blind media_relay (V021). */
struct CallSfuAttachDetail {
  std::string call_id;
  /** Hop PeerId (session key / multiaddr /p2p/ id). */
  std::string hop_peer_id;
  std::string hop_multiaddr;
  std::string quote_id;
  /** Local publisher stream_id for this sender (others subscribe). */
  uint32_t publisher_stream_id = 0;
};

/** Guest could not attach to owner-picked hop (V029). */
struct CallSfuAttachFailedDetail {
  std::string call_id;
  std::string identity;
  std::string failed_hop_peer_id;
  std::string error;
  /** Ordered PeerIds the guest can dial (durable/seed); owner intersects with its rank. */
  std::vector<std::string> preferred_hop_peer_ids;
  /**
   * This report's id, which the owner's answer (a CallHopRefuse's `in_reply_to`) names, so the guest can tell an answer
   * to a report it has since moved past (it began another attach) from a current one. Empty from older apps.
   */
  std::string report_id;
};

/** Owner refuses guest after hop-hint intersection empty (V029). */
struct CallHopRefuseDetail {
  std::string call_id;
  std::string identity;
  /** Stable reason id for logs (`no_shared_hop`). */
  std::string reason;
  /** User-facing sentence (already localized by sender). */
  std::string message;
  /**
   * The CallSfuAttachFailed (its `report_id`) this answers. Empty: a refusal at join, which answers no report, or one
   * from an older app.
   */
  std::string in_reply_to;
};

/** Receiver asks publisher for an IDR (V034). */
struct CallVideoRefreshDetail {
  std::string call_id;
  /** Publisher identity whose video_lo should keyframe. Empty = local publisher. */
  std::string identity;
};

/** H013: the caller stopped trying to reach the answerer for this call's media. */
struct CallConnectGiveUpDetail {
  std::string call_id;
  std::string identity;
};

/**
 * H011 L3.1c: dialer → answerer chosen immediate relay PeerId (no multiaddrs — H007 carve-out).
 */
struct CallCircuitR1Detail {
  std::string call_id;
  /** Immediate circuit relay PeerId (base58). */
  std::string circuit_r1;
};

/**
 * H012: punch candidate exchange over call-control (same collect as H009, no Amp introducer Session).
 */
/** K005: the sender's caps changed during the call (its mobility class flipped). */
struct CallCapsUpdateDetail {
  std::string call_id;
  std::string identity;
  CallPeerCaps caps;
};

struct CallPunchDetail {
  std::string call_id;
  std::string epoch_id;
  int window_ms = 2000;
  std::vector<std::string> addrs;
  /** Mesh PeerId of the sender (offer: initiator; answer: target). */
  std::string peer_id;
};

std::string GenerateCallId();
std::string CallMediaModeToString(CallMediaMode mode);
CallMediaMode CallMediaModeFromString(const std::string& value);
std::string CallSessionStateToString(CallSessionState state);
CallSessionState CallSessionStateFromString(const std::string& value);
std::string CallParticipantStateToString(CallParticipantState state);
CallParticipantState CallParticipantStateFromString(const std::string& value);
std::string CallControlTypeToWire(CallControlType type);
std::optional<CallControlType> CallControlTypeFromWire(const std::string& value);

} // namespace pp::calls
