#pragma once

#include "mesh/types/AddressDisclosure.h"
#include "media/types/IMediaSessionEngine.h"
#include "calls/CallControlCodec.h"
#include "calls/types/CallLifecycleTypes.h"
#include "calls/CallMediaError.h"
#include "calls/ICallSessionStore.h"
#include "calls/hub/CallReads.h"
#include "calls/hub/CallMeshGlue.h"
#include "pricing/types/PricingTypes.h"
#include "pricing/IInitiationBillingBook.h"
#include "conversation/types/IThreadCatalog.h"
#include "conversation/types/IThreadTranscript.h"
#include "core/people/IContactBook.h"
#include "core/people/types/ILocalAccount.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "calls/hub/CallControlClient.h"
#include "calls/hub/CallDeliveryPorts.h"
#include "conversation/types/ILiveSessionConversation.h"
#include "mesh/reach/PeerMediaRelayCaps.h"
#include "core/people/PeerAccountBook.h"
#include "calls/hub/CallInitiationBilling.h"
#include "calls/CallMediaKeyExchange.h"
#include "calls/hub/CallReachSignals.h"
#include "calls/hub/CallSessionEvents.h"
#include "common/runtime/OwnerOutbox.h"
#include "live/hub/LiveDevice.h"
#include "live/hub/LiveHost.h"
#include "live/LiveMediaClaim.h"
#include "calls/hub/CallDirectPathDeps.h"
#include "calls/hub/CallDirectPath.h"
#include "calls/hub/CallDirectPathQueries.h"
#include "calls/hub/CallHopPath.h"
#include "calls/hub/CallLivePolicy.h"
#include "calls/hub/CallSessionWorkflow.h"
#include "calls/hub/LiveCallMedia.h"
#include "calls/hub/SharedPorts.h"

#include "common/Error.h"
#include "common/Module.h"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

class CallDirectPath;

/**
 * This device's calls, the parts (V056 device level; p2p-av-calls PHASES § cm4): it owns them and wires
 * them — the session workflow (the rows' one writer), the live calls and each call's media
 * (LiveCallMedia: a call's `CallMedia` owns its 1:1 and group paths, built here), the seat, the hop
 * service, the inbound media doorway, the control client, the media keys, billing and the reach
 * signals — and routes the events they report. It decides nothing the user asked for: the UI's
 * intents and inbound call control go through CallSessionManager, which uses these parts. Owned by
 * CallStack; calls owner only.
 */
class CallDevice : public Module, private CallDirectPathQueries {
public:
  using RingChangedFn = std::function<void()>;
  using MediaRelayDeps = CallHopPath::MediaRelayDeps;

  CallDevice(const IThreadCatalog& threads, IThreadTranscript& transcript, IContactBook& contacts,
             const ILocalAccount& account, ICallSessionStore& sessions, const CallReads& reads,
             ICallMediaKeyStore& media_keys, CallDeliveryPorts delivery, ILiveSessionConversation* conversation,
             LiveHost& host);
  ~CallDevice() override;

  // --- The parts (CallSessionManager drives them) ----------------------------------------------
  const ICallSessionReader& Sessions() const { return sessions_; }
  const CallReads& Reads() const { return reads_; }
  CallSessionWorkflow& Workflow() { return workflow_; }
  /** The calls live on this device (admission → close). */
  const LiveCalls& Live() const { return live_calls_; }
  LiveCalls& Live() { return live_calls_; }
  /** Each live call's media. */
  LiveCallMedia& CallMediaOf() { return call_media_; }
  CallControlClient& Control() { return control_; }
  CallMediaKeyExchange& KeyExchange() { return key_exchange_; }
  /** The mesh's reach signals (H011 R1, H012 punch, K005 caps) carried to the active call's peer. */
  CallReachSignals& ReachSignals() { return reach_signals_; }
  const CallDeliveryPorts& Delivery() const { return delivery_; }
  /** The one media engine (the router reads whether it runs). */
  const IMediaSessionEngine& Engine() const { return media_; }
  /** The media seat (owned here: the calls' media arbitrate it). */
  const LiveMediaClaim& Seat() const { return seat_; }
  /** Harnesses that seed store rows directly admit the call the way the workflow would. */
  LiveCalls& LiveCallsForTest() { return live_calls_; }

  // --- Wiring (the stack) ----------------------------------------------------------------------
  /** Where the parts report their events (the stack binds it at build). */
  void SetOutbox(OwnerOutbox<SessionEvent> outbox);
  /** An event a part reported, back from the calls owner's queue. */
  void Handle(SessionEvent& event);
  void SetOnRingChanged(RingChangedFn callback);
  /** Second listener — the mesh's mobile listen must not overwrite UI chrome refresh. */
  void SetOnRingChangedMesh(RingChangedFn callback);
  /** Runs after anything that can change what the device shows (phase, Status, the shown call). */
  void SetOnCallStateChanged(std::function<void()> fn) { on_call_state_changed_ = std::move(fn); }
  /** Who hears the calls' messages (their data channel, TC009), on the owner; null: nobody. */
  void SetOnCallData(std::function<void(const CallDataEvent&)> fn) { on_call_data_ = std::move(fn); }
  /** Send a message on `call_id`'s data channel to its other participants (kept `lifetime_ms` for repair). */
  Roe<void> SendCallData(const std::string& call_id, const std::vector<uint8_t>& message, uint16_t lifetime_ms);
  /** What calls asks of this node's mesh and tells it (the stack's, once at build). */
  void SetMeshGlue(CallMeshGlue glue) { mesh_ = std::move(glue); }
  /** The glue, for a harness that adjusts one of it after the build. */
  CallMeshGlue& MeshGlue() { return mesh_; }
  void SetMediaRelayDeps(MediaRelayDeps deps);
  /** Optional initiation billing (outbound dial gate + inbound offer check). */
  void SetInitiationBillingStore(IInitiationBillingBook* store);
  /** Hub teardown: drop queued follow-ups (a roster fan-out) before the store and delivery go. */
  void DropFollowUps();
  /** Expose the private CallDirectPathQueries base for the 1:1 path's construction (MSVC-safe). */
  CallDirectPathQueries& AsDirectPathQueries() { return *this; }

  // --- The 1:1 path's device-level deps --------------------------------------------------------
  /**
   * Mesh media is wired: build the calls' 1:1 paths on `deps` (a new transport drops the paths built
   * so far and the doorway; else they are re-pointed at the new reach). Without a usable transport
   * the paths are dropped.
   */
  void AttachDirectPath(CallDirectPathDeps deps);
  /** Mesh media objects are being replaced: the paths let go of dial / reach (kept otherwise). */
  void DetachDirectPathReach();
  /** Before the transport stops: abort connects and let go of the paths' streams. */
  void PrepareDirectPathForStop(int wait_ms = 0);
  /** After the transport stopped (or at teardown): drop the paths. */
  void DropDirectPath();
  /** The 1:1 path's arming / progress ports over the calls' media progress. */
  CallDirectArmingPorts DirectArmingPorts();
  /** Build calls' 1:1 paths with `make` (empty: the product's); drops the paths built so far (tests). */
  void SetDirectPathFactoryForTest(CallDirectPathFactory make);

  // --- The mesh around the calls ---------------------------------------------------------------
  /** k5: the device's addresses moved. */
  void OnLocalNetworkMoved();
  /** k6: a call's path policy may have changed. */
  void OnPathPolicyChanged(const std::string& call_id);
  /** Cache media_relay ads from invite/accept caps (keyed by mesh PeerId). */
  void NotePeerMediaRelayCap(const std::string& peer_id, bool media_relay);
  /**
   * Remember mesh PeerId ↔ relay: for call-media stream ids (contacts often lack PeerId —
   * PreferLocal dogfood: Moto contact had only relay: so inbound hashed PeerId ≠ SFU stream).
   */
  void NoteMeshPeerIdForRelay(const std::string& relay_identity, const std::string& peer_id);
  bool PeerHasMediaRelayCap(const std::string& peer_id) const;
  std::vector<std::string> ListMediaRelayCapablePeerIds() const;

  // --- Media and call steps the router asks for ------------------------------------------------
  Roe<void> LeaveCall(const std::string& call_id, LiveCallEndReason reason = LiveCallEndReason::LocalLeave);
  Roe<std::string> LocalIdentity() const;
  Roe<CallRosterDetail> BuildRosterDetail(const std::string& call_id) const;
  Roe<void> SendDirect(const std::string& peer_identity, CallControlType type, const std::string& detail_json,
                       const std::string& display);
  void NotifyRingChanged();
  void NotifyCallStateChanged();
  void StopMediaIfCall(const std::string& call_id);
  void ScheduleStartDirectMedia(const std::string& call_id, const std::string& peer_identity, bool offerer);
  /** Our accept landed: kick the answerer's 1:1 start (and once more if it did not take). */
  void KickAnswererAfterAccept(const std::string& call_id);
  /**
   * V037: Lifecycle AcceptSucceeded (UI) re-arms answerer ScheduleStart when Status already
   * AllowsDirectPath — covers worker PostUI races that left seat bound Idle / no BeginSession.
   */
  void KickAnswererDirectMediaIfArmed(const std::string& call_id);

  // --- What the device shows (the stack publishes it) ------------------------------------------
  /** The call whose accept is in flight (clicked, or being accepted); empty if none. */
  std::string AcceptingCallId() const;
  /** Why the last accept failed; empty when it did not. */
  const std::string& LastError() const { return last_error_; }
  /** The locale key of `LastError` when calls worded it (empty: raw text, which the notice layer maps). */
  const std::string& LastErrorKey() const { return last_error_key_; }
  void SetLastError(std::string text) {
    last_error_ = std::move(text);
    last_error_key_.clear();
  }
  void ClearLastError() {
    last_error_.clear();
    last_error_key_.clear();
  }
  int64_t AloneUntilMs(const std::string& call_id) const { return workflow_.AloneUntilMs(call_id); }
  bool IsAwaitingSfuRecovery() const;
  /** Why the hop path is being recovered (the screen's status line). */
  CallRecovery Recovery() const;
  bool IsDirectConnectInFlight() const;
  std::optional<CallMediaError> TakeLastMediaError();
  /** Non-mutating read (UI snapshot); the GUI takes it through the owner. */
  std::optional<CallMediaError> PeekLastMediaError() const { return last_media_error_; }
  /** Clear only if still `seen` (the GUI showed it; a newer error stays). */
  void ClearLastMediaErrorIf(const CallMediaError& seen);
  /** The shown call's media activity line is dismissed (it lives on the call, V057 3). */
  void ClearMediaActivity();
  /** Combined hop health when SFU attached (empty otherwise). */
  LiveRelayHealth HopHealth() const;
  /** V067: the active call's participants nothing has come from for a few seconds. */
  /**
   * The participant `call_id`'s pair is with — where its signals go and whose class its policy reads (K013): the one the
   * call's 1:1 path runs with, else the rows' first other participant (none: no call).
   */
  std::optional<std::string> PairParticipant(const std::string& call_id) const;
  /** The shown call's live session as its screen reads it (empty: none). */
  LiveSessionView SessionView() const;
  /** 1:1 reach path from CallDirectPath (direct|punched|circuit); empty if unknown. */
  std::string MediaPathKind() const;
  LiveLinkCounters MediaLinkCounters() const;
  bool IsSfuAttached() const;

private:
  // Effects the owned parts ask for (topology / workflow host ports, CallMediaHost): one body each
  Roe<void> TopologyLeaveCall(const std::string& call_id);
  Roe<void> TopologyFanOutToJoined(const std::string& call_id, CallControlType type, const std::string& detail_json,
                                   const std::string& display, const std::string& skip_identity);
  void SetLastMediaError(CallMediaError error);
  void TopologyNoteMediaAttempted(const std::string& call_id);
  void RequestInboxSync();
  CallHopPath::HostPorts MakeTopologyHostPorts();
  /** What a call's group path reported (events up): move the call's state, or act for it. */
  void OnHopReport(const HopReport& report);

  // CallDirectPathQueries (the 1:1 path's questions)
  const LiveCall* LiveCallOf(const std::string& call_id) const override { return live_calls_.Find(call_id); }
  CallMedia* CallMediaOf(const std::string& call_id) override { return call_media_.Media(call_id); }
  Roe<std::optional<std::string>> PeerIdentityForCall(const std::string& call_id) const override;
  Roe<std::optional<std::string>> MeshPeerIdForAccount(const std::string& account) const override;
  Roe<std::optional<std::string>> RelayIdentityForMeshPeerId(const std::string& call_id,
                                                             const std::string& peer_id) const override;
  bool OwnAccountDevice(const std::string& call_id, const std::string& peer_id) const override;
  bool KnowsOwnAccountDevices() const override { return static_cast<bool>(mesh_.own_account_device); }
  std::optional<std::string> AcceptSentForCall(const std::string& call_id) const override;
  // What the 1:1 path reported (DirectReport)
  void ApplyArrival(const std::string& call_id, const std::string& identity, const std::string& peer_id);
  void ApplyAcceptOnLeg(const direct_report::AcceptOnLeg& accept);

  Roe<void> MaybeRotateMediaKey(const std::string& call_id, const std::string& leaver_identity);
  Roe<void> EndCallLocal(CallSession& session, const std::optional<int64_t>& duration_ms, LiveCallEndReason reason);
  /** Build the inbound doorway on `transport` (with the 1:1 path that takes its bundles). */
  void BuildDoorway(ILiveTransport& transport);
  LiveInboundPorts MakeDoorwayPorts();
  /** What the 1:1 path reported (events up): move the call's state, or call the path down. */
  void OnDirectReport(const DirectReport& report);
  void BindWorkflowHostPorts();
  CallSessionWorkflow::WirePorts MakeWorkflowWirePorts();
  /** What the session workflow reported (events up). */
  void OnWorkflowReport(const WorkflowReport& report);
  CallSessionWorkflow::ReachPorts MakeWorkflowReachPorts();
  void BindReachSignalPorts();
  CallHopArmingPorts MakeHopArmingPorts();
  CallHopPathSeatPorts MakeTopologySeatPorts();
  CallDirectSeatPorts DirectSeatPorts();
  /** The device-level 1:1 deps (V056): each call's path is built from them. */
  std::unique_ptr<CallDirectPath> MakeDirectPath(const std::string& call_id, uint64_t serial, LiveSession& session,
                                                 std::shared_ptr<std::atomic<bool>> hop_carries_media);
  /** Each call's group path is built from the device's hop service (V056). */
  std::unique_ptr<CallHopPath> MakeHopPath(const std::string& call_id, uint64_t serial, LiveSession& session,
                                           std::shared_ptr<std::atomic<bool>> hop_carries_media);

  /** What the screen reads of the active call's media paths. */
  CallMedia::View ActivePathsView() const;
  void BindSeat();
  /** The seat released (or was taken over): stop that call's media. */
  void StopMediaForSeat(const std::string& call_id, uint64_t epoch_at_post, bool force);
  /**
   * The 1:1 path failed for good (LS009 change 1): a 1:1 call ends with `failure` as its end record (as the next
   * event); a group call's leg waits for its relay, which brings it in or runs out (MediaUnavailable).
   */
  void OnDirectMediaFailed(const std::string& call_id, const LiveCallFailure& failure);
  /** The queued ending of a 1:1 call whose media failed (MediaUnavailable). */
  void EndOnMediaFailure(const std::string& call_id);
  /** A group's call (offered by a group, or to more than one other): its failed pair waits for the relay. */
  bool IsGroupCall(const std::string& call_id) const;
  void RetryAnswererKick(const std::string& call_id);
  /** Flush deferred inbox/TailSync when no ActiveLocalCall remains. */
  void MaybeCatchUpAfterCall();

  IContactBook& contacts_;
  /** Read-only here: the workflow writes the rows (V055). */
  const ICallSessionReader& sessions_;
  /** The calls' durable reads (the stack's; the screen asks the same). */
  const CallReads& reads_;
  ICallMediaKeyStore& media_keys_;
  CallDeliveryPorts delivery_;
  /** The conversation a call belongs to (the stack's; null: no thread resolved, groups not checked). */
  ILiveSessionConversation* conversation_;
  /** Live's host (live-products LP001): the engine, the device's live side, the doorway's routing; the stack's. */
  LiveHost& host_;
  IMediaSessionEngine& media_;
  /** This device's live side (live-sessions S3: the seat, the pair doorway, the relay view), lent by the stack. */
  LiveDevice& device_;
  /** The device's media seat (live's); before live_calls_ and the calls' media (they hold it: ports / resources). */
  LiveMediaClaim& seat_;
  uint64_t doorway_generation_ = 0;
  /** The device's hop side (V056): relay deps, hop ranking and planning; the hop path reads it. */
  LiveHopService hop_service_;
  /**
   * Calls' answers to live's policy port (live-sessions S4): lent to every call's live session and 1:1 path; reads the
   * hop ranking above. Before the calls' media, which hold it.
   */
  CallLivePolicy live_policy_;
  /** Before workflow_: the workflow drives it. */
  LiveCalls live_calls_;
  /** Each live call's `CallMedia` (after live_calls_, which it reads). */
  LiveCallMedia call_media_{live_calls_};
  /** Outbound call-control I/O (after delivery_ / the stores it borrows). */
  CallControlClient control_;
  /** The call's media keys between the peers (after control_, which carries them). */
  CallMediaKeyExchange key_exchange_;
  /** Initiation pricing the workflow applies on invite / accept. */
  CallInitiationBilling billing_;
  /** Reach signals over call-control (after control_, their carrier). */
  CallReachSignals reach_signals_;
  CallSessionWorkflow workflow_;
  // Swapped at mesh start / stop and lifecycle bind; read as one snapshot per operation.
  RingChangedFn on_ring_changed_;
  RingChangedFn on_ring_changed_mesh_;
  CallMeshGlue mesh_;
  /** PeerId → advertised media_relay (V030). Unknown = fail closed. */
  mesh::PeerMediaRelayCaps media_relay_caps_;
  /** mesh PeerId ↔ account learned from CallAccept / Invite / mDNS, over the contacts. */
  PeerAccountBook peer_accounts_;
  std::optional<CallMediaError> last_media_error_;
  /** Why the last accept failed (the workflow's ports write it). */
  std::string last_error_;
  std::string last_error_key_;
  std::function<void()> on_call_state_changed_;
  std::function<void(const CallDataEvent&)> on_call_data_;
  OwnerOutbox<SessionEvent> outbox_;
  /** What each call's 1:1 path is built from (device level, V056); empty: none attached. */
  CallDirectPathDeps direct_deps_;
  /** The probes the group path asks for (S5e 6d), on the same reach deps as the 1:1 paths; rebuilt when they change. */
  std::unique_ptr<mesh::PeerReachCoordinator> probe_reach_;
  void ReachPeer(const std::string& identity, std::function<void(bool)> done);
};

} // namespace pp::calls
