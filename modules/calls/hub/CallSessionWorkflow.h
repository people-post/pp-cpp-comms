#pragma once

#include "calls/CallControlCodec.h"
#include "calls/CallGuests.h"
#include "calls/CallKeyAuthority.h"
#include "calls/CallRemovedSet.h"
#include "calls/CallSummaryLogic.h"
#include "calls/CallTypes.h"
#include "common/Error.h"
#include "common/Module.h"
#include "conversation/types/IThreadCatalog.h"
#include "conversation/types/ThreadRecordTypes.h"
#include "calls/ICallSessionStore.h"
#include "calls/hub/CallInitiationBilling.h"
#include "calls/CallMediaKeyExchange.h"
#include "calls/hub/CallSessionEvents.h"
#include "common/runtime/OwnerOutbox.h"
#include "calls/hub/LiveCallMedia.h"
#include "calls/hub/CallReads.h"
#include "live/hub/LiveHopService.h"
#include "calls/hub/ICallSessionNotes.h"

#include <chrono>
#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * K014: after a peer's call-media `bye`, how long its call_leave (control lane: the mesh, else the
 * relay inbox) may take before the bye stands in for it.
 */
inline constexpr std::chrono::milliseconds kPeerByeLeaveGrace{5000};
/**
 * V070: while a 1:1 call this device placed rings, its circuit park is renewed this often — a reservation is a short
 * lease, and nothing else renews it before the call's path runs (which renews its own, CallDirectPath).
 */
inline constexpr std::chrono::milliseconds kRingParkRenewEvery{10000};

/**
 * Durable session / roster / invite-leave workflow (V044).
 * The session rows' one writer (V055) + CallSessionLogic transitions: the rest of calls reads the rows,
 * and a call's group path records its hop through ICallSessionNotes. Side effects via HostPorts from
 * CallDevice — not a second chrome SM. Nested clusters speak session needs (V048).
 */
class CallSessionWorkflow : public Module, public ICallSessionNotes {
public:
  /** Delivery / roster wire + chrome activity banners. */
  struct WirePorts {
    std::function<Roe<std::string>()> local_account_identity;
    std::function<Roe<void>(const std::string& peer, CallControlType type, const std::string& detail,
                            const std::string& display, bool urgent)>
        send_direct;
    /** The same signaling to each of `peers`, best-effort, off this loop (V058 2). */
    std::function<void(const std::vector<std::string>& peers, CallControlType type, const std::string& detail,
                       const std::string& display)>
        send_to_each;
    std::function<Roe<void>(const std::string& call_id, CallControlType type, const std::string& detail,
                            const std::string& display, const std::string& skip)>
        fan_out_joined;
    std::function<Roe<void>(const std::string& call_id, CallControlType type, const std::string& detail,
                            const std::string& display, const std::string& skip)>
        fan_out_joined_and_ringing;
    /**
     * The call's history line: a summary into its thread (the starter's side writes it); `local_only`
     * keeps it on this device (the app is going down: no sends).
     */
    std::function<Roe<void>(const std::string& thread_id, const CallSummaryDetail& summary, bool local_only,
                            SummaryWrite write)>
        send_summary;
    /**
     * This device's thread for an inbound call: the group's (`group_id`), else the DM with `inviter`.
     * Invites carry no thread id — the caller's is meaningless here.
     */
    std::function<std::optional<std::string>(const std::string& inviter, const std::optional<std::string>& group_id)>
        resolve_call_thread;
    std::function<Roe<CallRosterDetail>(const std::string& call_id)> build_roster_detail;
    /** Who is in a group now; none when unknown. Unset: group membership is not checked (tools). */
    std::function<std::optional<std::set<std::string>>(const std::string& group_id)> group_members;
    /**
     * V062: where an account stands in a group (member, may bring / remove guests); none when this device holds no
     * roster for it (a guest's). Unset: guests are not checked (tools).
     */
    CallGroupStandingFn group_standing;
    /** MC002 1: this device's copy of a group, which a group call's invite to a member carries. Unset or none: none. */
    std::function<std::optional<GroupCopyState>(const std::string& group_id)> group_copy_state;
    /**
     * MC002 3: a caller's copy of a group against this device's; behind or ahead, the conversation asks the caller for
     * a catch-up. Unset: Unknown.
     */
    std::function<GroupCopyOrder(const std::string& group_id, const GroupCopyState& theirs, const std::string& peer)>
        note_group_copy;
    /** The people of a call we answered or are in get our relay grant (CallDeliveryPorts). Unset: none. */
    std::function<void(std::vector<std::string> accounts)> grant_call_peers;

    bool IsBound() const { return static_cast<bool>(local_account_identity); }
  };

  /** The 1:1 start the session workflow schedules. */
  struct DuplexPorts {
    std::function<void(const std::string& call_id, const std::string& peer, bool offerer)> schedule_start_direct;
  };

  /** Hop-path / SFU attach outcomes observed by durable session. */

  /** Peer reach, caps, listen addrs. */
  struct ReachPorts {
    std::function<void(const std::string& identity, const std::vector<std::string>&)> register_peer_listen;
    std::function<void(const std::string& identity, const CallPeerCaps& caps, const std::vector<std::string>& listen)>
        note_caps_for_identity;
    /** The peer's caps for this call (invite / accept) — mobility feeds the call's path policy. */
    std::function<void(const std::string& call_id, const std::string& identity, const CallPeerCaps& caps)>
        note_call_peer_caps;
    /** H013: the relays we are parked on now — our CallAccept advertises them. */
    std::function<std::vector<std::string>()> parked_relays;
    /** H013: the relays the call's answerer advertised in its CallAccept (the caller tries them first). */
    std::function<void(const std::string& call_id, const std::vector<std::string>& relays)>
        note_call_peer_parked_relays;
    std::function<void(const std::string& identity)> prefetch_reach;
    /** Kick mesh circuit park (composition projects MeshConnectivity rendezvous ReserveOnBootstrapSeeds). */
    std::function<void()> ensure_circuit_ready;
    /**
     * Await circuit-ready (Accept gate): `done(ready)` once parked or at the timeout, from any thread
     * (the workflow reports it as an event). Never blocks the caller.
     */
    std::function<void(int timeout_ms, std::function<void(bool ready)> done)> park_circuit;
    std::function<void(const std::string& relay, const std::string& peer_id)> note_mesh_peer_id_for_relay;
    std::function<std::vector<std::string>()> local_listen_multiaddrs;
    /** Privacy: our listen addresses go only to peers this allows (unset = all). */
    std::function<bool(const std::string& peer)> may_learn_our_address;
    std::function<CallPeerCaps()> local_peer_caps;
    std::function<std::string()> local_mesh_peer_id;
  };

  struct HostPorts {
    WirePorts wire;
    DuplexPorts duplex;
    ReachPorts reach;

    bool IsBound() const { return wire.IsBound(); }
  };

  CallSessionWorkflow(const IThreadCatalog& threads, ICallSessionStore& sessions, const CallReads& reads,
                      LiveHopService& hops, CallMediaKeyExchange& key_exchange, CallInitiationBilling& billing,
                      LiveCalls& live_calls, LiveCallMedia& call_media);
  ~CallSessionWorkflow() override;

  void SetHostPorts(HostPorts ports);
  /** Where the workflow reports its follow-ups (its parent binds it). */
  void SetOutbox(OwnerOutbox<WorkflowEvent> outbox) { outbox_ = std::move(outbox); }
  /** Where it tells the device what changed (V057 2; its parent binds it). */
  void SetReports(OwnerOutbox<WorkflowReport> reports) { reports_ = std::move(reports); }
  /** A follow-up it reported, back from the calls owner's queue. */
  void Handle(WorkflowEvent& event);
  /**
   * Drop the follow-ups still to come (device teardown): roster fan-outs already reported — they must not
   * run against a store / delivery being torn down.
   */
  void DropFollowUps();
  /**
   * K014: `peer` ended the call on its device (its call-media `bye`). Its call_leave on the control
   * lane ends the call here as usual; if none came within the grace, the bye stands in for it
   * (ParticipantGone — a remote end, never a failure).
   */
  void NotePeerEndedCall(const std::string& call_id, const std::string& peer);
  /**
   * V067: nothing came from `identity` for the gone window (the group path's participant watch). MC004: on the key's
   * coordinator of those who would remain, taken as gone, as their call_leave would (ParticipantGone: the key rotates
   * without them, the roster says so, alone waits); on any other device kept in the call ("can't hear", logged). A
   * participant already out, or a call already over, changes nothing.
   */
  void NoteParticipantLost(const std::string& call_id, const std::string& identity);
  /**
   * MC003 5: `identity`'s own frames open under the call's key: they hold the key, so they accepted. A row of theirs
   * that is neither Joined nor Left (an accept and every roster naming them missed) becomes Joined; a Left stands until
   * they join again by their accept or a roster.
   */
  void NotePublisherHeard(const std::string& call_id, const std::string& identity);
  /** Test seam: the wait for call_leave after a peer's bye (production kPeerByeLeaveGrace). */
  void SetPeerByeLeaveGraceForTest(std::chrono::milliseconds grace) { peer_bye_leave_grace_ = grace; }
  /** Test seam: the caller's ring park renewal (production kRingParkRenewEvery). */
  void SetRingParkRenewForTest(std::chrono::milliseconds every) { ring_park_renew_every_ = every; }
  /**
   * Calls owner: start `call_id`'s alone-in-a-group-call wait at `since_ms` (util::MonotonicNowMs), as a peer leaving
   * would.
   */
  void SetAloneSinceForTest(const std::string& call_id, int64_t since_ms) { alone_since_ms_[call_id] = since_ms; }
  /** Calls owner: how soon a decision put off by an unreadable roster is tried again (1 s). */
  void SetUnreadRosterRetryForTest(int64_t ms) { unread_roster_retry_ms_ = ms; }
  /** Tests: the resends (the key with its roster, call_remove) as a sweep at `mono_ms` (MonotonicNowMs) runs them. */
  void ResendsForTest(int64_t mono_ms);
  static constexpr size_t kMissedGroupRingsRemembered = 64;
  /** Test seam: how many missed group rings are remembered (never above kMissedGroupRingsRemembered). */
  size_t MissedGroupRingsRememberedForTest() const { return missed_group_rings_reported_.size(); }
  /** Test seam: the number of the last peer bye noted (NotePeerEndedCall). */
  uint64_t LastPeerByeForTest() const { return last_peer_bye_; }
  /**
   * Test seam: `bye`'s grace for `peer` ends now, through the workflow's own event queue (epoch check included),
   * so a test need not wait out a real-time grace.
   */
  void EndPeerByeGraceForTest(const std::string& call_id, const std::string& peer, uint64_t bye);

  Roe<CallSession> StartCall(const std::string& origin_thread_id, bool video_allowed,
                             const std::vector<std::string>& invitee_identities);
  Roe<void> InviteParticipant(const std::string& call_id, const std::string& invitee_identity);
  /**
   * V062 3: take the guest `identity` out of the group's call `call_id` (this device's account is the group's owner or
   * an admin): `call_remove` to everyone else in it, then their leave here (the key rotates without them).
   */
  Roe<void> RemoveFromCall(const std::string& call_id, const std::string& identity);
  /**
   * V053: join group call `call_id` this device dropped out of (declined, missed, left): ask everyone
   * it was offered to; one in the call answers with an invite, accepted without ringing. Unanswered
   * within kJoinRequestTimeoutMs: the call is over.
   */
  Roe<CallSession> JoinCall(const std::string& call_id);
  /**
   * V067 8: this device was cut off from group call `call_id` long enough that the others took it as gone (and moved
   * the key on): ask to join again as JoinCall does, staying in the call meanwhile ("Reconnecting…"). The invite that
   * answers ends this device's part here (nothing sent: the others already took it as gone) and is accepted without
   * ringing. Unanswered: nothing changes here — the call's group path decides (CallParticipantLiveness).
   */
  Roe<void> RejoinCall(const std::string& call_id);
  /**
   * Accept a pending invite: checks → CallAccept + Joined + media arm. The circuit park is asked for,
   * not waited on. A failed accept leaves the call ringing.
   */
  Roe<void> AcceptInvite(const std::string& call_id, InitiationChargeDecision charge_decision);
  Roe<void> DeclineInvite(const std::string& call_id);
  Roe<void> LeaveCall(const std::string& call_id, LiveCallEndReason reason = LiveCallEndReason::LocalLeave);
  Roe<void> LeaveCallIfActiveExcept(const std::string& keep_call_id);
  /** Every end of a call on this device funnels here; `reason` is what ended it (LiveCall). */
  Roe<void> EndCallLocal(CallSession& session, const std::optional<int64_t>& duration_ms, LiveCallEndReason reason);
  Roe<void> MaybeRotateMediaKey(const std::string& call_id, const std::string& leaver_identity);
  /** Who stays joined if `leaver_identity` goes (this device included), as the key's rotation counts them. */
  Roe<std::vector<std::string>> JoinedWithout(const std::string& call_id, const std::string& leaver_identity) const;
  /** The key rotation among `remaining` (joined, this device included): only their coordinator rotates and sends it. */
  Roe<void> RotateMediaKeyAmong(const std::string& call_id, const std::vector<std::string>& remaining);
  /** A group call `identity` left (or declined) while its people could not be read: decided on a later sweep. */
  void DecideLaterUnread(const std::string& call_id, const std::string& identity, bool decline);
  /** The decisions DecideLaterUnread put off: made once readable, or from the live call after a few failed reads. */
  void ResolveUnreadRosters(const std::string& local_identity, int64_t mono_ms);
  /**
   * A member's CallMediaKey: kept until its roster is here too (one epoch, one sender), then taken or not as one
   * (MC008, CallKeyAuthority). A device with no key yet takes it at once.
   */
  Roe<void> HandleInboundMediaKey(const std::string& detail_json, const std::string& sender_identity,
                                  const std::string& local_identity);
  /**
   * The direct pair's doorway (live's load_key): a hello's `epoch` is taken when it is the call's current one, or the
   * one before within LiveKeyRing::kPreviousEpochGraceMs of moving on (`now_mono_ms`).
   */
  bool TakesHelloEpoch(const std::string& call_id, uint32_t epoch, int64_t now_mono_ms) const;
  /** This device's mic / camera in `call_id` changed: its participant row, then the roster to the others. */
  struct LocalMedia {
    std::optional<bool> audio_muted;
    std::optional<bool> video_enabled;
    std::optional<bool> on_hold;
    std::optional<bool> video_paused;
  };
  Roe<void> PublishLocalMedia(const std::string& call_id, const std::string& local_identity, LocalMedia media);

  // ICallSessionNotes (the call's group path)
  void NoteCallHop(const std::string& call_id, const std::string& hop_peer_id) override;
  void NotePlannedHop(const std::string& call_id, const CallPlannedHop& hop) override;
  void NoteParticipantLeft(const std::string& call_id, const std::string& identity) override;

  void SweepExpiredInvites();
  void AbandonOrphanedCallsAfterRestart();

  void SetPendingAcceptChargeDecision(InitiationChargeDecision decision);
  /** Set before AcceptClicked — consumed (and reset to false) by AcceptInvite. */
  void SetPendingAcceptVoiceOnly(bool voice_only);

  /** Peer remembered for Lifecycle KickAnswerer after Accept (peek; cleared on Leave). */
  void ClearPendingAnswererKick();
  bool PeekPendingAnswererKick(const std::string& call_id, std::string* peer_out) const;

  /** The newest invite still to answer, after sweeping the expired ones. */
  Roe<std::optional<PendingCallInvite>> TopPendingInvite();
  /** V053: when this device leaves the group call it waits alone in, util::MonotonicNowMs (0: not waiting). */
  int64_t AloneUntilMs(const std::string& call_id) const;
  /** This device is Joined in the call (not left it). */
  bool StillInCall(const std::string& call_id) const;
  /** Tells the device once per call that a group call rang here unanswered and undeclined (it counts as unread). */
  void ReportMissedGroupRing(const CallSession& session);

  /**
   * A call invite. Returns the call to answer at once: the inviter and this device called each
   * other at the same moment and the inviter's call won (CrossedCall), so ours gave way.
   */
  Roe<std::optional<std::string>> HandleInboundInvite(const std::string& detail_json,
                                                      const std::string& sender_identity, const ThreadMessage& message,
                                                      std::optional<int64_t> relay_created_at_ms,
                                                      std::optional<int64_t> relay_server_time_ms,
                                                      const std::string& local_identity);
  Roe<void> HandleInboundAccept(const std::string& detail_json, const std::string& sender_identity,
                                const std::string& local_identity);
  /**
   * B30: the answerer's call-media hello reached us before its CallAccept (late relay). For a 1:1
   * call we started whose remote is still invited, treat it as the accept (idempotent with the
   * real one, which may still arrive). No-op otherwise.
   */
  Roe<void> ApplyImplicitAccept(const std::string& call_id, const std::string& identity, const std::string& peer_id,
                                const std::string& local_identity);
  /**
   * V070 3: `identity`'s CallAccept came on its leg, under the call's key (`detail_json` as the message's). Applied as
   * the message would be while the answer is still on the way (unanswered, or implicit only); a no-op after it.
   */
  Roe<void> ApplyAcceptOnLeg(const std::string& call_id, const std::string& identity, const std::string& peer_id,
                             const std::string& detail_json, const std::string& local_identity);
  /** V070 3: the CallAccept detail this device sent for `call_id` (the last few calls); none when it sent none. */
  std::optional<std::string> AcceptSentForCall(const std::string& call_id) const;
  Roe<void> HandleInboundDecline(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundLeave(const std::string& detail_json, const std::string& sender_identity,
                               const std::string& local_identity);
  /** `sender_identity`: the lane's verified sender — joined, and in a call we are in, it gets our relay grant. */
  Roe<void> HandleInboundRoster(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundSfuAttach(const std::string& detail_json, const std::string& sender_identity);
  /** LS009 change 5: the group's owner named the group's relay by number (`call_group_relay`). */
  Roe<void> HandleInboundGroupRelay(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundSfuAttachFailed(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundHopRefuse(const std::string& detail_json, const std::string& sender_identity);
  Roe<void> HandleInboundVideoRefresh(const std::string& detail_json, const std::string& sender_identity);
  /** `sender_identity`: who ended it — a sender no longer in the call does not end it for those still in (V067 8). */
  Roe<void> HandleInboundEnded(const std::string& detail_json, const std::string& sender_identity,
                               const std::string& local_identity);
  /** Another of our devices took (or declined) this call — stop it ringing here, no history. */
  Roe<void> StopRingingAnsweredElsewhere(const std::string& call_id, const std::string& local_identity);
  /** V053: someone the call was offered to asks to join — invite them if this device is in it. */
  Roe<void> HandleInboundJoinRequest(const std::string& detail_json, const std::string& sender_identity,
                                     const std::string& local_identity);
  /** V062 3: someone in the call takes a guest out of it — checked against the group's roster (CallGuests.h). */
  Roe<void> HandleInboundRemove(const std::string& detail_json, const std::string& sender_identity,
                                const std::string& local_identity);
  /**
   * V053 / V058 3: `identity` is no longer in the group (`nullopt`: the group ended — nobody is), so no longer in
   * its call: taken as gone (the key rotates without them); this device, if it is the one, leaves. One invited who
   * never joined (declined, missed) or already left holds a key too (every invite carries it): the key rotates without
   * them as well.
   */
  void OnGroupMembersGone(const std::string& group_id, const std::optional<std::string>& identity);
  /**
   * A device of `identity` was unlinked (its newest card no longer lists it). Every invite and every rotation sent that
   * device the call's key, so each live or ringing call where `identity` has a row moves its key on among who is
   * joined; the new key goes only to the devices the newer card lists. `identity` stays in the call.
   */
  void OnAccountDevicesRemoved(const std::string& identity);
  /**
   * The key gate (CallMediaKeyExchange::SetKeyGate): whether `identity` may be handed `call_id`'s key. Allowed only
   * while the call goes on, to a row that may still join (any state but Removed; an invite afresh needs none and takes
   * a removed guest back) and, in a group's call whose roster this device holds, to a member now or a guest (their
   * row says who brought them, or our invite brings them as one).
   */
  bool MayHoldCallKey(const std::string& call_id, const std::string& identity, KeyHandout why) const;
  /**
   * MC007: a removed set carried with a key, an invite or a roster from `sender_identity` — each entry through the one
   * sender check (TakesRemovalFrom), merged by its larger count, then applied (ApplyRemovedSet).
   */
  void TakeRemovals(const std::string& call_id, const CallRemovals& removals, const std::string& sender_identity,
                    const std::string& local_identity);

private:
  /**
   * A participant row written (the workflow is the rows' one writer, V055), and the call's media told who is in. A
   * removed guest's row stays Removed: only an invite afresh (`fresh_invite`) writes over it.
   */
  Roe<void> WriteParticipant(const CallParticipant& row, bool fresh_invite = false);
  /** Who is joined in `call_id`, by the rows, with each other's sender state (none: unreadable, or this device
   * unknown). */
  std::optional<CallMediaPeople> PeopleJoined(const std::string& call_id) const;
  /**
   * LS007: the call's live session admits and removes its participants and hears their sender state (V060) as the rows
   * say (no media yet: nothing).
   */
  void TellMediaWhoIsIn(const std::string& call_id);
  bool IsGroupCall(const CallSession& session) const;
  /** Every participant the call was offered to but this device (any state), one by one. */
  void SendToEveryoneOffered(const std::string& call_id, CallControlType type, const std::string& detail_json,
                             const std::string& display, const std::string& local_identity);
  /** The call is over: those last known in it are marked left (it is no longer joinable). */
  void MarkEveryoneLeft(const std::string& call_id, const std::string& local_identity);
  /** Join requests nobody answered (the call ended); a group call left alone for 5 min. `mono_ms`: MonotonicNowMs. */
  void SweepJoinsAndAloneCalls(const std::string& local_identity, int64_t mono_ms);
  /** Ask everyone `call_id` was offered to for a way in (V053); the earliest joiner still in answers. */
  Roe<void> SendJoinRequest(const std::string& call_id, const std::string& local_identity);
  /** V067 8: whether `invite` answers this device's ask back into a call it is still in. */
  bool AnswersRejoin(const CallInviteDetail& invite, const std::string& sender_identity) const;
  /** V067 8: this device's part of `call_id` ends here so the answering invite takes it back in (nothing is sent). */
  void EndOurPartToRejoin(const std::string& call_id, const std::string& local_identity);
  /** The ask back into `call_id` is off (this device left it, or its part ended another way). */
  void DropRejoin(const std::string& call_id);
  /** V062: this device checks guests in `session`: a group's call, with a standing port bound. */
  bool ChecksGuests(const CallSession& session) const;
  /** V062: `account`'s standing in the call's group; none: no roster here (or guests not checked). */
  std::optional<CallGroupStanding> StandingIn(const CallSession& session, const std::string& account) const;
  /** V062 2: whether this device may add `invitee` to `session`, and as a guest or not. */
  CallAddVerdict DecideAdd(const CallSession& session, const std::string& local_identity,
                           const std::string& invitee) const;
  /**
   * V062 2: log the entries of a received roster for `session` that do not check out against this device's copy of the
   * group's list. They are kept (MC002 5): the screen labels them (CallMembershipOf).
   */
  void LogUncheckedEntries(const CallSession& session, const std::vector<CallRosterEntry>& entries,
                           const std::string& local_identity) const;
  /** A roster this device holds that lacks `identity`; a roster it does not hold (nullopt) is not "out". */
  bool KnownOutOfGroup(const std::string& group_id, const std::string& identity) const;
  /** `identity` is no longer in the call (left, or out of its group; `gone_as` Removed: a guest taken out). */
  Roe<void> ParticipantGone(const std::string& call_id, const std::string& identity, const std::string& local_identity,
                            CallParticipantState gone_as = CallParticipantState::Left);
  /** A guest taken out of `call_id` (call_remove): Removed here, the key moving on without them. */
  Roe<void> GuestRemoved(const CallParticipant& row, const std::string& local_identity);
  /**
   * MC007: `call_id`'s removed set; when not held (a restart, a rejoin), rebuilt from the rows' `removal_n` (a Removed
   * row with none counts as 1).
   */
  CallRemovedSet& RemovedSet(const std::string& call_id) const;
  /** MC007: one count into the set (logged when the set is full); whether it moved. */
  bool MergeRemoval(const std::string& call_id, const CallRemovalCount& count);
  /**
   * MC007 7, 8, 10: the set onto the rows. A removed identity whose row is labelled a guest becomes Removed (a removal,
   * as a call_remove's: the key moves on without them; this device's own account, there as a guest, leaves); anyone
   * else's stays held. A readmitted one's Removed row is lifted (Left: they may join again). Every row keeps its count.
   */
  void ApplyRemovedSet(const std::string& call_id, const std::string& local_identity);
  /** MC007: a grown set goes to the key's coordinator with the roster, and from the coordinator to everyone in the call. */
  void ShareGrownRemovedSet(const std::string& call_id, const std::string& local_identity);
  /** The roster this device sends for `call_id` (the host's), with the call's removed set. */
  Roe<CallRosterDetail> BuildRoster(const std::string& call_id) const;
  /** V053: a group call's invite that arrived too late to ring: recorded as missed, still joinable. */
  void RecordMissedGroupCall(const CallInviteDetail& invite, const std::string& sender_identity,
                             const std::string& local_identity, int64_t created_at);

  /**
   * `co_invitees`: everyone StartCall is inviting now. Their rows are written only after each
   * invite is on the wire (V045), so the roster snapshot lists them as Invited explicitly — every
   * invitee sees the whole invite list (V050), not the part sent before it.
   */
  Roe<void> InviteParticipant(const std::string& call_id, const std::string& invitee_identity,
                              const std::vector<std::string>& co_invitees, bool reply_to_join = false);
  /** Remote accepted (CallAccept, or implicitly by its media hello): join, key, media kickoff. */
  Roe<void> ApplyRemoteAccept(const CallAcceptDetail& accept, const std::string& identity,
                              const std::string& local_identity, bool implicit);
  /** The accept once the call is marked Accepting: the invite, the charge, the row, CallAccept, media. */
  Roe<void> CommitAccept(const std::string& call_id, InitiationChargeDecision charge_decision, bool voice_only_accept,
                         const std::string& local_identity);
  // --- StartCall steps ---
  /** Invitees given, no ring pending, a direct / group thread, payable: the origin thread. */
  Roe<Thread> CheckCanStartCall(const std::string& origin_thread_id, const std::vector<std::string>& invitee_identities,
                                const std::string& local_identity);
  /** A new call id + first media key, the session and our Joined row (on disk only). */
  Roe<CallSession> CreatePlacedSession(const Thread& thread, bool video_allowed, const std::string& local_identity);
  /** History, planned hop, invite everyone; then end the current call and admit the new one (Deciding). */
  Roe<void> PlaceCall(CallSession& session, const std::vector<std::string>& invitee_identities,
                      const std::string& local_identity);
  /** "Call started" in the origin thread's history. */
  /** The starter's summary of a call that just ended (no-op on an invitee's side). */
  void SendSummary(const CallSession& session, LiveCallEndReason reason, SummaryWrite write = SummaryWrite::Final);
  /** Invite every invitee (control thread warmed first), then prefetch their reach. */
  Roe<void> InviteAll(const std::string& call_id, const std::vector<std::string>& invitee_identities,
                      const std::string& local_identity);
  // --- InviteParticipant steps ---
  /** Not ended, room to join, and a hop for a third participant (V021). */
  Roe<void> CheckCanInvite(const CallSession& session);
  /** Privacy: whether `peer` may get our listen addresses in call signalling. */
  bool MayLearnOurAddress(const std::string& peer) const {
    return !host_.reach.may_learn_our_address || host_.reach.may_learn_our_address(peer);
  }
  /**
   * The CallInvite for `invitee_identity`: roster + co-invitees, wrapped media key (`why`: through the key gate),
   * listen addrs, caps, offer.
   */
  Roe<CallInviteDetail> BuildInvite(const CallSession& session, const std::string& local_identity,
                                    const std::string& invitee_identity, const std::vector<std::string>& co_invitees,
                                    int64_t expires_at, KeyHandout why);
  /** The invite is on the wire: the invitee Ringing, its pending row, the offer booked, the LiveCall's peer. */
  Roe<void> RecordInviteSent(const CallSession& session, const CallInviteDetail& invite);
  // --- HandleInboundInvite steps ---
  /**
   * This device's own unanswered 1:1 call to `peer`, when `peer` just invited us to another one:
   * both called each other at once. For a group's invite: our call of that group nobody has joined
   * yet (V053: one call per group). Both sides keep the call with the lower id (the same choice on
   * each side, no message needed): the loser's side answers the winner and drops its own.
   */
  std::optional<CallSession> CrossedCall(const CallInviteDetail& invite, const std::string& peer,
                                         const std::string& local_identity) const;
  /**
   * The invite crossed a call of ours that `peer` already answered (for a group's invite: our call of that group
   * someone joined, V053): both called at once, `peer`'s call lost (ours has the lower id) and gave way to ours, and
   * its invite reached us late (a relay). Within kCrossedInviteAfterMs of our call's start: past it, an invite from
   * the same peer is a call of its own.
   */
  std::optional<CallSession> CrossedAnsweredCall(const CallInviteDetail& invite, const std::string& peer,
                                                 const std::string& local_identity) const;
  static constexpr int64_t kCrossedInviteAfterMs = 10'000;
  /** Our call won: their invite never rings, and a redelivery of it is ignored (Ended here). */
  void SwallowCrossedInvite(const CallInviteDetail& invite, const std::string& inviter);
  /** Already joined / ended here, an offer below our floor (declined), or a stale replay. */
  bool ShouldIgnoreInvite(const CallInviteDetail& invite, const std::string& sender_identity,
                          const std::string& local_identity, std::optional<int64_t> relay_created_at_ms,
                          std::optional<int64_t> relay_server_time_ms);
  /** The pending invite and the Ringing session (re-armed TTL); probes the planned hop. */
  Roe<CallSession> StoreRingingInvite(const CallInviteDetail& invite, const std::string& inviter,
                                      const ThreadMessage& message, const std::string& local_identity);
  /** The invite's roster, the inviter Joined, self Ringing. */
  void SeedInviteRoster(const CallInviteDetail& invite, const std::string& inviter, const CallSession& session,
                        const std::string& local_identity);
  /** The inviter's listen addrs, mesh PeerId, caps; prefetch its reach. */
  void NoteInviterReach(const CallInviteDetail& invite, const std::string& inviter);
  // --- ApplyRemoteAccept steps ---
  /** The accepter's mesh PeerId, and (a real accept) its caps. */
  void NoteAccepterReach(const CallAcceptDetail& accept, const std::string& identity, bool implicit);
  /** The accepter Joined, the session moved on (and narrowed for a voice answer); the stored session. */
  Roe<std::optional<CallSession>> CommitRemoteJoin(const CallAcceptDetail& accept, const std::string& identity,
                                                   bool implicit);
  /** Send the key, note the hop report, pick the path (1:1 schedules the offerer's start); roster after. */
  void StartMediaAfterRemoteAccept(const CallAcceptDetail& accept, const std::string& identity,
                                   const std::string& local_identity, bool implicit);
  // --- CommitAccept steps ---
  /** The pending invite this device may accept (not expired). */
  Roe<PendingCallInvite> LoadAcceptableInvite(const std::string& call_id, const std::string& local_identity);
  /** The stored session, or one built from the invite. */
  CallSession SessionRowForAccept(const PendingCallInvite& pending);
  /** Room to join, and the call not ended meanwhile. */
  Roe<void> CheckAcceptJoinable(const std::string& call_id);
  /** Build and send our CallAccept to `inviter` (listen addrs, caps, hop report, pricing). */
  Roe<CallAcceptDetail> SendCallAccept(const std::string& call_id, const std::string& local_identity,
                                       const std::string& inviter, bool narrow_to_voice, int64_t offer_minor,
                                       InitiationChargeDecision charge_decision);
  /** Joined in the store and on the LiveCall. */
  Roe<void> CommitLocalJoin(CallSession& row, const std::string& local_identity);
  /** Our relay grant to everyone joined in `call_id` but us (we answered or joined it). */
  void GrantJoinedPeers(const std::string& call_id, const std::string& local_identity);
  /** Our relay grant to `accounts`, when a host is bound to give it. */
  void GrantCallPeers(std::vector<std::string> accounts);
  /** Another accept / a leave moved on while our CallAccept was on the wire: leave this one. */
  bool AcceptSuperseded(const std::string& call_id);
  /** The call's `CallMedia` picks the path; a 1:1 call schedules the answerer's start. */
  void ArmMediaAfterAccept(CallSession& row, const std::string& inviter, const CallAcceptDetail& accept);
  void PostRosterAfterAccept(const std::string& call_id, const std::string& inviter, const std::string& local_identity);
  void SendRosterAfterAccept(const workflow_event::RosterAfterAccept& after);
  void SendRosterAfterRemoteAccept(const workflow_event::RosterAfterRemoteAccept& after);
  const IThreadCatalog& threads_;
  ICallSessionStore& sessions_;
  /** The calls' durable reads (the stack's): what this device is in, what it may join. */
  const CallReads& reads_;
  /** The device's hop side (planning, ranking): the group hop at a placed call, an accept's report. */
  LiveHopService& hops_;
  /** The call's media keys between the peers (owned by CallDevice). */
  CallMediaKeyExchange& key_exchange_;
  /** Initiation pricing on invite / accept (owned by CallDevice). */
  CallInitiationBilling& billing_;
  /** The calls live on this device (owned by CallDevice); driven where the store rows change. */
  LiveCalls& live_calls_;
  LiveCallMedia& call_media_;
  HostPorts host_;
  OwnerOutbox<WorkflowEvent> outbox_;
  OwnerOutbox<WorkflowReport> reports_;
  /** Names the follow-ups reported so far; `DropFollowUps` bumps it and the older ones are dropped. */
  uint64_t followup_epoch_ = 0;
  /** K014: how long a peer's call-media bye waits for its call_leave before standing in for it. */
  std::chrono::milliseconds peer_bye_leave_grace_ = kPeerByeLeaveGrace;
  /** V070: the caller's ring park renewal. */
  std::chrono::milliseconds ring_park_renew_every_ = kRingParkRenewEvery;
  /** V070 3: the CallAccept details this device sent, newest last (a few calls): the leg carries them again. */
  std::vector<std::pair<std::string, std::string>> accepts_sent_;
  /**
   * K014: byes still waiting for their peer's call_leave, by call and peer → the bye's number. The
   * peer's leave or rejoin settles one: the grace then never ends the peer's next join.
   */
  std::unordered_map<std::string, uint64_t> pending_peer_byes_;
  /**
   * MC003: a roster whose sender lacks someone this device has joined gets ours back, to that sender alone — once per
   * gap (call, sender → the joined it lacked), so two devices that disagree for good do not answer each other forever.
   */
  std::map<std::pair<std::string, std::string>, std::string> roster_gaps_answered_;
  void AnswerARosterThatLacksSomeone(const CallRosterDetail& roster, const std::string& sender,
                                     const std::string& local);
  uint64_t last_peer_bye_ = 0;
  void EndForPeerBye(const workflow_event::PeerByeGraceOver& over);
  /**
   * V070 1: the caller awaits from the invite — it parks at the tap (beside the invite, never before it) and keeps the
   * park while its 1:1 call rings; at every end of the ring (an answer, a decline, its cancel, the time limit) the
   * renewal stops and the reservation lapses with its lease.
   */
  void RenewRingPark(const workflow_event::RingParkRenew& renew);
  /** V070: a call this device placed to one peer outside a group (the caller parks and the callee dials). */
  static bool IsOneToOneInvite(const CallSession& session, const std::string& local_identity,
                               const std::string& invitee_identity, const std::vector<std::string>& co_invitees);
  /** The peer's join that a pending bye was about is over (it left, or joined again). */
  void SettlePeerBye(const std::string& call_id, const std::string& peer);
  InitiationChargeDecision pending_accept_charge_ = InitiationChargeDecision::Waive;
  bool pending_accept_charge_set_ = false;
  bool pending_accept_voice_only_ = false;
  std::string pending_answerer_kick_call_id_;
  std::string pending_answerer_kick_peer_;
  /** V053: calls this device asked to join → until when it waits for the invite (util::MonotonicNowMs). */
  std::unordered_map<std::string, int64_t> join_requested_until_ms_;
  /** V053: join requests re-sent to anyone in the call (no answer from the earliest joiner). */
  std::unordered_set<std::string> join_any_retry_sent_;
  /** V067 8: of those, the calls this device is still in and asks back into (RejoinCall). */
  std::unordered_set<std::string> rejoining_in_place_;
  /**
   * Group calls already reported as missed rings: a repeated end or a replayed invite counts once. Only the most
   * recent kMissedGroupRingsRemembered are kept (oldest forgotten first): a duplicate comes within moments.
   */
  std::unordered_set<std::string> missed_group_rings_reported_;
  std::deque<std::string> missed_group_rings_order_;
  /** V053: group calls this device is alone in → since when. */
  std::unordered_map<std::string, int64_t> alone_since_ms_;
  /**
   * A group call someone left or declined while its people could not be read: the decision still to make (who is
   * left: the alone wait, the media key; for a decline, whether anyone is left to call). Tried again on the sweep.
   */
  struct UnreadRosterDecision {
    std::vector<std::string> leavers;
    bool left = false;
    bool decline = false;
    int failed_reads = 1;
    int64_t next_try_ms = 0;
  };
  std::unordered_map<std::string, UnreadRosterDecision> unread_roster_;
  /** The alone check's failed reads of a call's people, in a row. */
  std::unordered_map<std::string, int> alone_unread_reads_;
  int64_t unread_roster_retry_ms_ = 1'000;
  /** The last sweep: a long gap means the app slept, and the alone waits start over. */
  int64_t last_alone_sweep_ms_ = 0;
  /** The key's coordinator's sends (no ack on the wire): a few after a rotation, then one at a steady pace. */
  struct PairSends {
    int64_t rotated_at_ms = 0;
    int64_t last_ms = 0;
    /** Of those after the rotation. */
    size_t sent = 0;
  };
  std::unordered_map<std::string, PairSends> pair_sends_;
  /** The key again, each time with the roster as it stands then. */
  void ResendPairs(const std::string& local_identity, int64_t mono_ms);
  /** `key` and this device's roster at its epoch to each of `peers`. */
  void SendPair(const std::string& call_id, const CallMediaKeyExchange::EpochKey& key,
                const std::vector<std::string>& peers, const std::string& local_identity);

  // --- Whose key is the call's (MC008) ---
  /**
   * Per call this device was in or rung for: the key held and who gave it, what waits for its other half, what is due.
   * Kept past its part in the call, for the keys it held (CallKeyAuthority::EndStay).
   */
  std::map<std::string, CallKeyAuthority> key_authority_;
  /** `call_id`'s, made of the key it began with here when there is none yet. */
  CallKeyAuthority& KeyAuthorityOf(const std::string& call_id);
  /** This device's part in the call is over, or starts afresh. */
  void EndKeyStay(const std::string& call_id);
  /** Whether a key for `call_id` is weighed at all: this device is in the call, or being let in. */
  bool TakesKeysFor(const std::string& call_id, const std::string& local_identity) const;
  /** `offer`'s key was the call's here before, in this stay or an earlier one. */
  bool HeldBefore(const std::string& call_id, const CallKeyAuthority& authority, const CallKeyOffer& offer) const;
  /** Per call: who this device has not heard for the gone window, and has had no word from since. */
  std::map<std::string, std::set<std::string>> not_heard_;
  int64_t last_due_step_ms_ = 0;
  /** `sender`'s key once its roster is here too: taken, or refused (someone taken out is in it: our roster goes back). */
  void TakePairFrom(const std::string& call_id, const std::string& sender_identity);
  void TakeKey(const std::string& call_id, const CallKeyOffer& offer, std::set<std::string> without);
  /** The session moves to the key at `epoch`, stored already, and the call's media installs it. */
  void MoveToKey(const std::string& call_id, uint32_t epoch, const std::string& key_id, CallMediaKeyOrigin origin);
  /** `who` is in the call now: the key's coordinator sends them its key. */
  void NoteJoined(const std::string& call_id, const std::string& who, const std::string& local_identity);
  /** NoteJoined for everyone joined now who was not in `joined_before` (a roster just applied). */
  void NoteThoseJoinedSince(const std::string& call_id, const std::vector<std::string>& joined_before,
                            const std::string& local_identity);
  /** `by` was taken out of the call or the group: those it alone had said were gone are in it again. */
  void ReturnThoseMarkedBy(const std::string& call_id, const std::string& by);
  /** A rotation that is due and does not come: the next in line makes it, and a device that is not next asks back in. */
  void StepDueRotation(const std::string& local_identity, int64_t mono_ms);
  bool IsKeyCoordinator(const std::string& call_id, const std::string& identity) const;
  /** Everyone with a row in `call_id`. */
  std::set<std::string> IdentitiesOf(const std::string& call_id) const;
  /** The roster of `call_id` at key `epoch`, encoded; none when unreadable (logged). */
  std::optional<std::string> RosterAtEpoch(const std::string& call_id, uint32_t epoch) const;
  /** A guest this device took out of a call, the call_remove resent at the key's resend times while they stay out. */
  struct RemoveResend {
    std::string call_id;
    std::string guest;
    bool guest_told = false; // in the call or ringing when removed: told too
    int64_t removed_at_ms = 0;
    size_t sent = 0;
  };
  std::vector<RemoveResend> remove_resends_;
  /** MC007: each call's removed set (dropped when this device's part of the call ends; the rows keep the counts). */
  mutable std::map<std::string, CallRemovedSet> removed_sets_; // a cache of the rows' counts, rebuilt on demand
  /** When each call moved to its current epoch here (monotonic ms): the doorway's grace for the one before. */
  std::map<std::string, int64_t> epoch_moved_at_ms_;
  void ResendRemoves(const std::string& local_identity, int64_t mono_ms);
  /** Everyone but this device in `call_id`, ringing or invited: whom a call_remove goes to. */
  std::vector<std::string> InOrRinging(const std::string& call_id, const std::string& local_identity) const;
  /** V053: the group's members at the last check, per group call this device is in or rung for. */
};

} // namespace pp::calls
