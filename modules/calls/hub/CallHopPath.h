#pragma once

#include "calls/hub/SharedPorts.h"
#include "calls/types/CallLifecycleTypes.h"
#include "calls/CallControlCodec.h"
#include "calls/CallGroupRelay.h"
#include "live/hub/LiveHopPick.h"
#include "live/hub/LiveHopPlan.h"
#include "calls/ICallSessionReader.h"
#include "calls/hub/ICallSessionNotes.h"
#include "live/hub/LiveEngineHandle.h"
#include "live/hub/ILivePolicy.h"
#include "live/hub/LiveRelayPath.h"
#include "live/hub/LiveSession.h"
#include "live/hub/LiveRelayCaps.h"
#include "calls/SoftMigrateLogic.h"
#include "core/people/IContactBook.h"
#include "core/people/MeshHopPolicy.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "live/hub/LiveHopService.h"
#include "calls/hub/CallHopPathHostPorts.h"
#include "calls/hub/CallSessionEvents.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "calls/hub/CallLiveSignals.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/runtime/OwnerSteps.h"
#include "live/LiveAdaptation.h"
#include "live/LiveMediaClaim.h"
#include "live/LiveSessionPath.h"
#include "calls/CallParticipantLiveness.h"
#include "amp/L1/Clock.h"

#include "common/Error.h"
#include "common/Module.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <chrono>
#include "mesh/media_plane/MediaRelayAttach.h"
#include "live/hub/LiveFrameChannel.h"
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Hop arming / progress — Topology consumer contract (V048).
 * Empty ports = permissive (unit tests). Owner projects into owned Workflow migrate ports.
 */
struct CallHopArmingPorts {
  std::function<bool()> hop_ops_allowed;
  std::function<bool()> soft_migrate_may_arm;
  std::function<const char*()> arming_debug_name;

  bool IsBound() const { return static_cast<bool>(hop_ops_allowed); }
};

/**
 * What topology asks of the media seat (V046; hop-migrate gets a subset, CallHopMigrateSeatPorts). Being replaced
 * by the per-call media session (p2p-av-calls V055, PHASES § cm3).
 */
struct CallHopPathSeatPorts {
  std::function<bool(const std::string& call_id)> is_bound;
  std::function<std::string()> bound_call_id;
  std::function<LiveMediaClaim::Token(const std::string& call_id)> acquire;
  std::function<bool(const LiveMediaClaim::Token& token)> allows_path_op;
  std::function<void(const std::string& call_id)> note_start;

  bool IsBound() const { return static_cast<bool>(is_bound); }
};

/**
 * SFU soft-migrate / attach-wait / hop pick (V021 + V025) — V036 Phase 3 **Hop path** plugin
 * under LiveMediaClaim. Pure who-picks / wait / fan-out live in lib/calls SoftMigrateLogic /
 * CallHopAttachLogic; this adapter runs them on the calls owner.
 * Attach StartDuplex requires a seat token when the seat is wired.
 *
 * One object for the call's group path (V057 6): the planner, the move to the hop (SoftMigrate), the
 * attach and the guest reattach, over one hop state it alone writes.
 */
class CallHopPath : public Module, private ILiveRelayPathHost {
public:
  using HostPorts = CallHopPathHostPorts;
  using MediaRelayDeps = LiveHopRelayDeps;

  /**
   * The group path of `call_id` (V056): built for that call by its `CallMedia`, lives with it. `session` is the call's
   * live session (live-sessions S3): the path drives the engine through its handle, seals and opens with its one key
   * ring and steps its participants' clocks; it outlives the path. `clock` (its owner's: `MonotonicNowClock` in the
   * product, a test's `VirtualClock`) times the attach wait, liveness, adaptation and the keys' windows, and its media
   * channel's on the data threads; it outlives the path and its channel.
   */
  CallHopPath(std::string call_id, const ICallSessionReader& sessions, ICallSessionNotes& notes,
              const IContactBook& contacts, LiveSession& session, LiveHopService& hops, const pp::adp::Clock& clock);
  const std::string& CallId() const { return call_id_; }
  ~CallHopPath() override;
  CallHopPath(const CallHopPath&) = delete;
  CallHopPath& operator=(const CallHopPath&) = delete;

  void SetHostPorts(HostPorts ports);
  /** The call's "the hop carries its media" flag, written as the hop attaches / detaches (its 1:1 path reads it). */
  void SetCarriesMediaFlag(std::shared_ptr<std::atomic<bool>> flag) { path_.SetSeatedFlag(std::move(flag)); }
  /** The device's relay deps are about to change: stop watching the relay client (it is still alive). */
  void UnwatchRelay();
  /**
   * The device's relay deps changed (mesh start / stop): watch the relay client again. Under a live hop call, a client
   * with no session for it is a lost session: the guest reattach starts (OnGuestSfuTransportLost).
   */
  void OnRelayDepsChanged();
  /** Required for SFU E2E AEAD (V032). */
  void SetMediaKeyStore(ICallMediaKeyStore* keys);
  /** The device's network came back or moved (the hop path, as the direct path's OnLocalNetworkChanged). */
  void OnLocalNetworkMoved() { path_.OnNetworkMoved(); }
  /** A new media epoch for `call_id` is stored: the hop path switches to it (V003; V068: ours once the others hold it). */
  void OnMediaKeyInstalled(const std::string& call_id, CallMediaKeyOrigin origin) {
    if (call_id == call_id_) {
      InstallMediaKey(call_id, origin);
    }
  }
  /** V046 exclusive media bind / epoch via ports. */
  void SetSeatPorts(CallHopPathSeatPorts ports);
  /** V048 hop arming / progress — empty ports = permissive (unit tests). */
  void SetHopArmingPorts(CallHopArmingPorts ports);
  /** Where the path reports its events to itself (the device binds it). */
  void SetOutbox(OwnerOutbox<HopPathEvent> outbox);
  /** Where the hop path reports to the calls it serves (events up; V055). */
  void SetReports(OwnerOutbox<HopReport> reports);
  /** An event it reported, back from the calls owner's queue. */
  void Handle(HopPathEvent& event);
  /** One of the call's live session's events (through its outbox, CallMedia's): each kind to its handler. */
  void HandleLiveEvent(const LiveEvent& event);

  bool IsAwaitingSfuRecovery() const;
  /** This guest's hop transport was lost and is not back yet (the call screen reads Reconnecting). */
  bool IsSfuAttached() const;
  /** Hop driver: SoftMigrate / hint / N≥3 / recovery — the call's 1:1 stream closing is expected. */
  bool ExpectsGroupMedia(const std::string& call_id) const;
  bool IsOnSfuForCall(const std::string& call_id) const;
  /** Soft-migrate / attach-wait in flight (suppress ICE→SFU re-entry + stale LeaveCall). */
  bool IsSoftMigrateInFlight() const;
  /** Why the hop path is being recovered, for the screen (one reason; path decisions use the above). */
  CallRecovery Recovery() const;
  bool IsSfuAttachWaitActive() const;

  void BeginSfuAttachWait(const std::string& call_id);
  void ClearSfuAttachWait();
  void PollPendingSfuAttach();

  void OnMediaStopped(const std::string& call_id);

  /** `user`: calls' own sentence for the reason (shown as is), empty when `reason` is raw text. */
  void EjectParticipantAfterMigrateFailure(const std::string& call_id, const std::string& identity,
                                           const std::string& reason, const std::string& user);

  /** SoftMigrate with quote / attach as completions (no thread parks on them). */
  void MaybeSoftMigrateToSfuAsync(const std::string& call_id, SoftMigrateTrigger trigger,
                                  const std::string& prefer_hop_peer_id, uint64_t expected_gen,
                                  std::function<void(Roe<void>)> on_done);
  void AttachLocalToSfuAsync(const std::string& call_id, const CallSfuAttachDetail& attach,
                             std::function<void(Roe<void>)> on_done);

  /**
   * After local AcceptInvite: attach via hint, soft-migrate, or clear wait for 1:1.
   * Returns true if an SFU path was scheduled (caller should not start P2P).
   */
  bool OnLocalAcceptJoined(const std::string& call_id, size_t n_joined, const std::optional<std::string>& sfu_hint);
  /**
   * The call's pair failed in a group call (LS009 change 1, amended): wait for the group's relay. A relay the owner
   * named that this device recorded while its own count still said two (the notice could not be taken then) is taken
   * now.
   */
  void WaitForGroupRelay(const std::string& call_id);

  /**
   * After inbound CallAccept raised joined count: soft-migrate or clear SFU wait.
   * Returns true if SFU path was taken (caller should not start P2P offerer).
   */
  bool OnRemoteAcceptJoined(const std::string& call_id, size_t n_joined, const std::string& joiner_identity);

  /**
   * After CallRoster updated local joined count (mid-call invite path): initiator may SoftMigrate.
   */
  void OnJoinedCountObserved(const std::string& call_id, size_t n_joined);

  /**
   * Peer learned media_relay=true (caps). SoftMigrate re-pick for N≥3 / attach-wait only
   * (V038 — never nudge plain 1:1 onto PreferLocal SoftMigrate).
   */
  void OnPeerMediaRelayCapLearned(const std::string& call_id, const std::string& peer_id);

  /**
   * `sender` fanned the attach out. Attached to another hop, a guest follows only the hop owner's
   * attach (V050: the owner moved the group); others' attaches there are publisher announces.
   */
  Roe<void> OnInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach,
                               const std::string& sender = {});
  /**
   * LS009 change 5: the group's owner named the group's relay by number. A member follows the owner's newer notices
   * (moving there when it names another relay) and nothing else (DecideGroupRelayNotice).
   */
  Roe<void> OnInboundGroupRelay(const std::string& call_id, const CallGroupRelayDetail& notice,
                                const std::string& sender);
  /** The group's relay as this device knows it (the owner's last numbered word; version 0: none). */
  const CallGroupRelay& GroupRelay() const { return group_relay_; }
  /**
   * Someone left (their row is Left): the owner by the rule may have changed. LS009 change 5's hand-over: this device,
   * now the owner and on the group's relay, says so at one more than the version it knows; a member applies the new
   * owner's notice that arrived before the old owner's leave did.
   */
  void OnGroupOwnerMayHaveChanged(const std::string& call_id);
  /** Guest attach failed with hop preferences (V029) — initiator only. */
  void OnInboundSfuAttachFailed(const CallSfuAttachFailedDetail& detail);
  /** Owner refused guest after empty hop intersection (V029). */
  void OnInboundHopRefuse(const CallHopRefuseDetail& detail);

  void RefreshAdaptation(const std::string& call_id);
  void RefreshAdaptation(const std::string& call_id, bool camera_user_wants);
  /** Re-Subscribe hop streams for all currently Joined peers (late join / roster). */
  void SyncSfuSubscriptions(const std::string& call_id);
  uint32_t PublisherStreamIdForLocal() const;
  /** Hop health when SFU attached (V032). */
  LiveRelayHealth HopHealth() const;
  void OnParticipantGone(const std::string& call_id, const std::string& identity);

  /**
   * One step of the session's path for the relay seat (LS009 machine 2: the relay's take, seat and loss), reported
   * when it moves the path (and, `report_keep`, when it keeps it: a status decided here). Whether the relay may act is
   * asked before it steps. A take that supersedes the pair's connect lets the pair go (LS009 change 7).
   */
  void StepPath(LivePathEvent event, const std::string& call_id, bool report_keep = false);
  /** The relay takes the call over (a soft migrate, a move to the group's next relay): reports Migrating. */
  void StepMove(const std::string& call_id);

  /**
   * Tests (live-sessions S2's simulator): the call's hop data plane, so a test's engine port sends through the send
   * function the engine gets (`MakeSendFn`) and reads what the channel opened. Never used by the product.
   */
  std::shared_ptr<LiveFrameChannel> MediaChannelForTest() const { return channel_; }

private:
  void ReportSfuAttachFailedToInitiator(const std::string& call_id, const std::string& failed_hop,
                                        const std::string& error);
  /** `in_reply_to`: the guest's report this answers (empty: a refusal at join). */
  void RefuseGuestNoSharedHop(const std::string& call_id, const std::string& guest_identity,
                              const std::string& in_reply_to = {});
  /**
   * A new attach of ours begins (or we are seated): an open failure report is moved past (its answer, if it comes, is
   * stale), and a failure of the new attempt is reported again, even on the same hop.
   */
  void CloseOpenReport(const char* why);
  void RefuseGuest(const hop_path_event::RefuseGuest& refuse_event);
  /** Run `step` as the next event (owner). */
  void Defer(std::function<void()> step);
  std::vector<std::string> DialableHopPeerIds() const;
  /**
   * A migrate finished with its generation current: release the flight. True when the call is on the hop now (the
   * attach wait, subscriptions and the deferred attach settled, the ring refreshed) — nothing more to do.
   */
  bool SettleFinishedMigrate(const std::string& call_id);
  /** Joined remotes of the call (local excluded) — the peers SoftMigrate scope / LAN checks cover. */
  std::vector<std::string> JoinedRemoteIdentities(const std::string& call_id, const std::string& local_identity) const;
  bool IsActiveCallForTopology(const std::string& call_id) const;
  /** Tell the joined that the call is on `hop_peer_id` (our publisher stream with it): a seat notice. */
  void FanOutSfuAttachForHop(const std::string& call_id, const std::string& hop_peer_id);
  /** The owner's held move onto `prefer` runs now (it waits again behind a flight that still runs). */
  void RunHeldMove(const std::string& call_id, const std::string& prefer);
  /** The owner's move onto `prefer`, asked while a flight runs: it waits (one take, one next). */
  void HoldMove(const std::string& prefer);
  /** The take waiting for the flight runs now (a held notice is followed; a held move is made). */
  void FlushNextTake();
  /** What the relay's steps read (the product's arming, the group's size, the invite's hint, the seat). */
  struct HopFacts {
    bool allows_relay_path = false;
    bool should_arm_relay = false; // N≥3
    bool has_relay_hint = false;
    bool relay_attached = false;
  };
  HopFacts HopFactsFor(const std::string& call_id) const;
  /** The attach wait's deadline came (its manager's current arm): the planner's expiry, then the poll's word. */
  void OnAttachWaitTimerFire();
  /** Learn publisher_stream_id from CallSfuAttach even when roster lacks that peer (dogfood). */
  void NoteRemotePublisherFromAttach(const CallSfuAttachDetail& attach);
  /** A migrate flight runs for `call_id` (this path's call). */
  bool MigrateFlightBusyFor(const std::string& call_id) const;
  // Local accept steps (OnLocalAcceptJoined → invite hint / group without hint / stay direct).
  void AttachFromInviteHint(const std::string& call_id, const std::string& hop_peer_id);
  void FinishInviteHintAttach(const std::string& call_id, const LiveRelayPath::Take& take, const Roe<void>& ok);
  /** Take the group's relay as recorded (the owner's latest word); false when this call does not take one now. */
  bool TakeGroupRelay(const std::string& call_id);
  void JoinGroupWithoutHint(const std::string& call_id, size_t n_joined);
  void StayDirectAfterAccept(const std::string& call_id, size_t n_joined);
  // Remote accept steps.
  /** A joiner that missed the SoftMigrate fan-out is told the hop (the hop itself, or the call's owner). */
  void RefanOutHopForJoiner(const std::string& call_id, const std::string& joiner_identity);
  void FinishRemoteAcceptMigrate(const std::string& call_id, const std::string& joiner_identity,
                                 const LiveRelayPath::Take& take, const Roe<void>& mig);
  // Hop hint (guest could not reach our hop) steps.
  bool IsStickyInitiator(const std::string& call_id, const std::string& local_identity) const;
  /**
   * V050: attached to another hop and the owner fanned out a new one — let go of ours. True = detached. Only an owner
   * that does not number its moves (a released app) moves the group by `call_sfu_attach` (OwnerAttachIsAMove).
   */
  bool LeaveHopForOwnerMove(const std::string& call_id, const CallSfuAttachDetail& attach, const std::string& sender);
  /** Seated on another relay than `relay`, and a move may run: let go of the seat. True = detached. */
  bool LeaveSeatForMove(const std::string& call_id, const std::string& relay);
  // The group's relay (LS009 change 5).
  /** The owner names `relay` the group's at one more than the version it knows, to everyone joined. */
  void AnnounceGroupRelay(const std::string& call_id, const std::string& relay, const std::string& relay_multiaddr);
  /** The owner tells `to` (empty: everyone joined) the group's relay as it stands: no new number. */
  void TellGroupRelay(const std::string& call_id, const std::string& to);
  /** The group's owner by the rule now (the earliest joined); empty: no rows. */
  std::string GroupOwnerOf(const std::string& call_id) const;
  /**
   * LS009 change 5: the group's relay is lost and the owner's own re-takes are spent: the owner leaves it and picks
   * the next (not the lost one), which it names at one more; the members follow that number. Not the owner: nothing.
   */
  void RepickAfterRelayLost(const std::string& call_id);
  void FinishRelayLostRepick(const std::string& call_id, const LiveRelayPath::Take& take, const Roe<void>& mig);
  bool HopHintMayLeavePreferLocal(const std::string& prefer_hop_peer_id) const;
  bool IsOnOrHintedHop(const std::string& call_id, const std::string& hop_peer_id) const;
  /** `report_id`: the guest's report the move answers (a refusal, if the move fails, names it). */
  void StartHopHintRepick(const std::string& call_id, const std::string& prefer, const std::string& guest,
                          const std::string& report_id);
  void FinishHopHintRepick(const std::string& call_id, const std::string& guest, const std::string& report_id,
                           const LiveRelayPath::Take& take, const Roe<void>& mig);
  // Inbound CallSfuAttach steps (OnInboundSfuAttach → expect → settle without dial → start → finish on the calls owner).
  bool ExpectsInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach) const;
  void DeferInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach);
  /** True when the attach is settled without dialing (already attached, coalesced, deferred, refused). */
  bool SettleInboundSfuAttachWithoutDial(const std::string& call_id, const CallSfuAttachDetail& attach);
  bool RefusePrivateHopMultiaddr(const std::string& call_id, const CallSfuAttachDetail& attach);
  void StartInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach);
  void FinishInboundSfuAttach(const std::string& call_id, const CallSfuAttachDetail& attach,
                              const LiveRelayPath::Take& take, const Roe<void>& ok);
  void FinishSupersededInboundSfuAttach(const std::string& call_id, const LiveRelayPath::Take& take,
                                        const Roe<void>& ok);

  /** SoftMigrate in-flight / hop pick race state. */
  /** Deferred inbound CallSfuAttach + last failure. Calls owner only (hop migrate and topology). */
  struct InboundAttachGate {
    /** This path's call's last attach failed (on last_fail_hop). */
    bool last_failed = false;
    std::string last_fail_hop;
    /** Our CallSfuAttachFailed still waiting for the owner's answer (its report_id); an attach begun since closes it. */
    std::string open_report_id;
    /** A report was closed by an attach begun before its answer came (DecideHopRefuse). */
    bool report_superseded = false;
  };

  // The hop state (V057 6: one owner — this path; the migrate flight, the attach wait and the seat's recovery are its
  // relay path's, path_, live's since live-sessions S4b).
  InboundAttachGate inbound_gate_;
  /** The group's relay (LS009 machine 4): the owner's last numbered word, as sent (owner) or followed (member). */
  CallGroupRelay group_relay_;
  /** S5e 6d: the seat lost long (the gone window) with no word from the owner takes the owner as gone. */
  void OnSeatLostLong(const hop_path_event::SeatLostLong& due);
  void OnPeerProbed(const hop_path_event::PeerProbed& probed);
  void OnProbeDue(const hop_path_event::ProbeDue& due);
  /** Both probes answered (or the round's budget ran out): the owner gone, or look again after another window. */
  void JudgeProbes();
  std::optional<bool> probe_owner_;
  std::optional<bool> probe_other_;
  std::string probe_other_id_;
  /** The probe round in flight: answers from an earlier one (a reach that outlived its budget) change nothing. */
  uint64_t probe_round_ = 0;
  uint64_t probe_timer_ = 0;
  uint64_t seat_lost_armed_ = 0;
  uint64_t seat_lost_timer_ = 0;
  uint64_t seat_lost_version_ = 0;
  std::string seat_lost_owner_;
  /**
   * A notice from a member who is not the owner yet (the old owner's leave has not reached this device): the latest,
   * applied when its sender becomes the owner (a hand-over that overtook the leave).
   */
  struct EarlyGroupRelay {
    CallGroupRelayDetail notice;
    std::string sender;
  };
  std::optional<EarlyGroupRelay> early_group_relay_;
  /**
   * The call's media keys (V003 epochs, V068's hold): its live session's one ring, for every attach of this path, so a
   * reattach or a move to another hop changes the seat, not the keys (live-sessions LS002 rule 3).
   */
  const std::shared_ptr<LiveKeyRing> keys_;
  /**
   * Calls' policy, as the call's live session was lent it (live-sessions S4, ILivePolicy): the relays a pick ranks, the
   * quote's payment gate, the guest reattach's pace.
   */
  const ILivePolicy& policy_;
  /** The hop's data plane (frames, keys, publisher streams; the session's): shared with the relay's I/O. */
  std::shared_ptr<LiveFrameChannel> channel_;

  // --- The move to the hop and the attach (was CallHopMigrateWorkflow; V046 / V047, merged by V057 6) ---
  /** A follow-up of those flows, back from the calls owner's queue. */
  void HandleMigrateEvent(HopMigrateEvent& event);
  /** The call moved to a new media epoch (V003): the live hop attach seals with its key from now. */
  void InstallMediaKey(const std::string& call_id, CallMediaKeyOrigin origin);
  struct HopPick;

  /** The path manager's timers, back from the queue. */
  void HandlePathEvent(LiveRelayPathEvent& event);

  // SoftMigrate steps (MaybeSoftMigrateToSfuAsync → gate → control thread → live's pick walks the hops in order).
  /** False when the arming state settles the request here (`on_done` already called). */
  bool PassSoftMigrateArmingGate(const std::string& call_id, SoftMigrateTrigger trigger,
                                 const std::string& prefer_hop_peer_id, const std::function<void(Roe<void>)>& on_done);
  void RunSoftMigrate(const std::string& call_id, SoftMigrateTrigger trigger, const std::string& prefer_hop_peer_id,
                      uint64_t expected_gen, std::function<void(Roe<void>)> on_done);
  SoftMigrateAction DecideFirstSoftMigrate(const HopPick& pick, SoftMigrateTrigger trigger,
                                           const std::vector<CallParticipant>& participants);
  /** Re-pick while attached: true when settled on the current hop, false after detaching to re-pick. */
  bool SettleRepickOnCurrentHop(HopPick& pick, const std::string& prefer_hop_peer_id);
  /** The walk's verdict (live's pick): the hop recorded and announced, or the pick's failure in calls' words. */
  void OnHopPicked(HopPick& pick, LiveHopPick::Result result);
  /** Live's ask for this pick: the call's other members, the named hop or the invite's planned one. */
  LiveHopAsk HopAskFor(const HopPick& pick, const std::string& prefer_hop_peer_id) const;
  /** Walk `ranked` with live's pick: calls' words before each attach, calls' attach, the verdict to `OnHopPicked`. */
  void WalkHops(std::shared_ptr<HopPick> pick, const LiveHopAsk& ask, std::vector<LiveRelayCandidate> ranked);
  void FailHopPick(HopPick& pick, const std::vector<std::string>& failures);
  void RecordPickedHop(HopPick& pick, const std::string& hop_peer_id);

  // Hop attach steps (AttachLocalToSfuAsync → claim → key → local hop / relay → CompleteHopAttach on the calls owner).
  /** True = this attempt owns the attach; false = coalesced into another (done, not an error). */
  Roe<bool> ClaimHopAttachFlight(const std::string& call_id, const CallSfuAttachDetail& attach);
  std::function<void(Roe<void>)> ReleaseHopAttachFlightOnError(const std::string& call_id, const std::string& hop,
                                                               std::function<void(Roe<void>)> on_done);
  void ReleaseDirectAfterHopAttach(const LiveSeatAttach& at);

  // --- What live's relay path asks of the call (ILiveRelayPathHost): calls' key, request, checks, engine hold, words
  /** The call's current epoch key from calls' store, taken into the session's ring (fail closed). */
  Roe<void> LoadKey(LiveSeatAttach& at) override;
  mesh::MediaRelayAttachRequest SeatRequest(const LiveSeatNotice& target) override;
  std::string RelayAddr(const std::string& relay) override;
  bool MayHostSeats() override;
  int64_t OwnRelayUpBps() override;
  uint32_t LocalStream() override;
  /** The call's row notes the hop, the quote sizes adaptation, the call's media holds its seat for the hop. */
  void OnSeatAnswered(const LiveSeatAttach& at, int64_t up_bps) override;
  /** Calls' admission (V048): the media seat's token, the hop's arming, the media cancel generation, the call active. */
  Roe<void> Admits(const LiveSeatAttach& at) override;
  bool HoldsMedia() override;
  Roe<void> StartEngine(MediaPacketSendFn send) override;
  void StopEngine(const char* why) override;
  bool SessionActive() override;
  void RefreshAdaptation() override;
  /** The planner reads Live; a fresh start lets the 1:1 leg go once the hop is heard. */
  void OnSeatLive(const LiveSeatAttach& at, bool fresh) override;
  void OnReattaching(int attempt) override;
  void OnReattached() override;
  void OnReattachSlow() override;
  void InstallCurrentKey() override;
  Error Failure(LiveErrorCode code) override;
  void ReleaseDirectSettled(const hop_migrate_event::ReleaseDirectAfterAttach& release);
  void ReleaseDirectFor(const std::string& call_id);
  /** Call policy for a relay attach: session id / auth = call id; quote sized by roster + video. */
  mesh::MediaRelayAttachRequest MakeRelayAttachRequest(const std::string& call_id,
                                                       const CallSfuAttachDetail& attach) const;

  /** The move-to-hop / attach flows' follow-ups (their events; steps share `steps_`). */
  OwnerOutbox<HopMigrateEvent> migrate_outbox_;

  /** `call_id` is this path's call; else logs `what` and says no (a mis-routed call). */
  bool ForThisCall(const std::string& call_id, const char* what) const;

  /** The one call this path serves. */
  const std::string call_id_;
  HostPorts host_;
  /** Calls' wire for live's signals (seat notices, a seat's trouble, a refusal, a keyframe ask), on `host_`'s lane. */
  CallLiveSignals signals_;
  const ICallSessionReader& sessions_;
  /** The call's row changes go to its one writer (the session workflow). */
  ICallSessionNotes& notes_;
  const IContactBook& contacts_;
  /** This call's handle on the engine (V057). */
  /** The call's live session (CallMedia's): its events come back through the outbox this path gives it. */
  LiveSession& session_;
  std::shared_ptr<LiveEngineHandle> engine_;
  ICallMediaKeyStore* media_keys_ = nullptr;
  SharedPorts<CallHopPathSeatPorts> seat_;
  SharedPorts<CallHopArmingPorts> arming_;
  /** The device's hop side (V056): relay client / hop discovery, ranking and V050 planning. */
  LiveHopService& hops_;
  const MediaRelayDeps& relay_deps_;
  LiveHopRanking& ranking_;
  LiveHopPlanning& planning_;
  /** The path's clock (monotonic ms; any thread may read it). */
  const pp::adp::Clock& clock_;
  /**
   * The call's seat on its hop (live's LiveRelaySeat, the session's since live-sessions S5c): the attach, the frame
   * reader, the subscriptions and the transport-loss watch, on the device's relay client (read each time from the
   * deps this path lends it).
   */
  LiveRelaySeat& Seat() { return *session_.RelaySeat(); }
  OwnerOutbox<HopPathEvent> outbox_;
  OwnerOutbox<HopReport> reports_;
  /** Finish steps waiting for their Continue event. */
  OwnerSteps steps_;

  /** Coordinator timers (attach-wait deadline, publisher re-announce) drop once we are gone. */
  /**
   * V050: at the first group migrate — keep the planned hop, make the one adjustment (replaces the
   * session's planned hop), or refuse the joiner. False = joiner refused (no migration now).
   */
  bool ResolveGroupHopForJoin(const std::string& call_id, const std::string& joiner_identity);
  /** Joined remotes of the call other than `guest` (the members a hop change must suit). */
  std::vector<std::string> JoinedMembersOtherThan(const std::string& call_id, const std::string& guest) const;
  /** V050: per call, guest → the hop the group moved to for it (one change per joiner). */
  /** Guest → the hop it was moved to after its attach failed (this call). */
  std::map<std::string, std::string> hop_hint_repicked_;
  /** Guest → how often we sent it back to the hop it failed on (RetrySameHop, at most kMaxSameHopRetries; this call). */
  std::map<std::string, int> same_hop_retries_;
  /** V050: a joined remote this device invited whose CallAccept has not arrived yet. */
  bool AwaitsOwnInviteeAccept(const std::string& call_id, const std::string& local_identity) const;

  // --- V067: each participant's liveness (the windows: lib/calls CallParticipantLiveness; the clocks and their tick:
  // live's relay path, which reports what each step finds as the session's events; the words and what the call does
  // about it: here) ---
  /** The path's step came due: step it and re-judge the adaptation; what it found comes back as LiveEvents. */
  void OnLivenessDue(const live_relay_path_event::LivenessDue& due);
  void OnLiveEvent(const live_event::Left& left);
  /**
   * An announced stream heard with no participant on it, by whose row it is: one not joined nor left is taken as
   * joined (MC003 5); a Left stands and its stream goes (MC005).
   */
  void OnLiveEvent(const live_event::Heard& heard);
  void OnLiveEvent(const live_event::Quiet& quiet);
  void OnLiveEvent(const live_event::CutOff& cut_off);
  void OnLiveEvent(const live_event::TakenAsGone& taken);
  void OnLiveEvent(const live_event::GaveUp& gave_up);
  /** The data track's events are the call's media's (CallMedia::HandleLiveEvent), never the group path's. */
  void OnLiveEvent(const live_event::DataMessage&) {}
  void OnLiveEvent(const live_event::DataLost&) {}
  void OnLiveEvent(const live_event::DataWake&) {}
  // In-band signals, joining and the session's own work are for sessions without a control lane (live-products LP002):
  // calls has its own lane and roster, and never asks for them.
  void OnLiveEvent(const live_event::Signal&) {}
  void OnLiveEvent(const live_event::JoinAsked&) {}
  void OnLiveEvent(const live_event::JoinRefused&) {}
  void OnLiveEvent(const live_event::Work&) {}
  /** The call's live session's liveness watch (built on calls' windows, CallLivenessWindows). */
  ParticipantLivenessWatch& liveness_;
  /** The call's session opens its relay path on what this path lends it (S5c): calls' seal context, relay and signals. */
  LiveRelayPath& OpenRelayPath();
  /**
   * The call's relay path (live's LiveRelayPath, held by the call's live session since S5c; the path manager of
   * live-sessions S4b and the relay leg of S5, folded in S5b): the migrate flight and its generation, the relay attached / attaching and a move waiting for the flight,
   * the attach wait, the seat taken and kept (the guest reattach loop), the streams the hop carries (announced and
   * joined, the keyframe ask on a first subscribe, a leaver's stream dropped) and the participants' liveness tick
   * (V067) — on this path's channel and seat, the session's engine handle, participants and their liveness watch, its
   * signals and calls' policy (who is in the call: the session's participants, which calls' workflow admits). This path
   * decides, and what the call does about what it reports.
   */
  LiveRelayPath& path_ = OpenRelayPath();
  /** The hop pick on this path (live's; calls say who picks and when). */
  LiveHopPick pick_{relay_deps_, ranking_, policy_, path_};
};

} // namespace pp::calls
