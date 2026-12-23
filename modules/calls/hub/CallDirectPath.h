#pragma once

#include "calls/hub/CallLivePolicy.h"
#include "live/hub/ILivePolicy.h"
#include "live/LivePathPolicy.h"
#include "media/types/MediaPacket.h"
#include "calls/ICallSessionReader.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "live/hub/LiveEngineHandle.h"
#include "calls/hub/CallDirectPathQueries.h"
#include "calls/CallMediaError.h"
#include "live/LiveMediaClaim.h"
#include "calls/hub/CallSessionEvents.h"
#include "common/runtime/OwnerOutbox.h"
#include "live/LiveSessionPath.h"
#include "calls/hub/CallHopRelayDeps.h"
#include "calls/hub/CallDirectPathDeps.h"
#include "calls/hub/CallMedia.h"
#include "live/hub/LivePairPath.h"
#include "live/hub/LiveSession.h"
#include "live/hub/LiveDoorway.h"
#include "mesh/reach/PeerReachCoordinator.h"
#include "live/types/ILiveTransport.h"
#include "amp/L1/Clock.h"

#include "common/Module.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * What the 1:1 path asks of the calls it serves: may it run now (the call's Status arms one planner). Its
 * outcomes go up as reports (DirectReport). Empty ports = permissive (unit tests).
 */
struct CallDirectArmingPorts {
  std::function<bool()> direct_ops_allowed;
  std::function<const char*()> arming_debug_name;

  bool IsBound() const { return static_cast<bool>(direct_ops_allowed); }
};

/**
 * MediaSeat façade for Direct path (V048 Bridge facet).
 * Bridge must not hold LiveMediaClaim* — Stack projects.
 */
struct CallDirectSeatPorts {
  std::function<LiveMediaClaim::Token(const std::string& call_id)> acquire;
  std::function<bool(const LiveMediaClaim::Token& token)> allows_path_op;
  std::function<LiveMediaClaim::Token()> current_token;
  std::function<std::string()> bound_call_id;
  std::function<void(const std::string& call_id)> note_start;

  bool IsBound() const { return static_cast<bool>(acquire); }
};

/**
 * 1:1 call media (m1 / V026) — V036 Phase 3 **Direct path** plugin under LiveMediaClaim. Runs the engine through its
 * call's LiveEngineHandle (V057) with Opus frames over ILiveTransport (Amp). Path Start / ReleaseTransport require a
 * seat token when the seat is wired.
 */
class CallDirectPath : public Module {
public:
  /**
   * The 1:1 path of `call_id` (V056): built for that call by its `CallMedia`, lives with it. Its clocks are its
   * owner's (a test passes one `VirtualClock` for both): `clock` (`MonotonicNowClock` in the product) times the
   * connect timeout, the stream gone and TX-only waits; `wait_clock` (`MonotonicClock`, steady_clock) the short waits
   * that never span a suspend — a seed park, the inbound rebind throttle on the transport's I/O thread. Both are safe
   * to read from any thread and outlive the path and every callback it hands out.
   */
  CallDirectPath(std::string call_id, CallDirectPathQueries& host, const ICallSessionReader& sessions,
                 ICallMediaKeyStore& media_keys, LiveSession& session, ILiveTransport& direct,
                 mesh::PeerReachPorts reach, const pp::adp::Clock& clock, const pp::adp::Clock& wait_clock);
  const std::string& CallId() const { return call_id_; }
  /** The call's "the hop carries its media" flag: once set, 1:1 frames are dropped (before any traffic). */
  void SetHopCarriesMediaFlag(std::shared_ptr<const std::atomic<bool>> flag) {
    receive_->relay_carries_media = std::move(flag);
  }
  ~CallDirectPath();

  std::string PairPeer() const { return media_peer_identity_; }
  bool MeshConnectMissingMic() const;
  /** The last bootstrap seed park for this connect timed out: no seed reachable (VPN / firewall). */
  bool MeshConnectSeedUnreachable() const;
  /** The call's media is no longer failed (connected again, restarted, stopped): connect failed or dropped. */
  void ClearMediaFailure();
  void PollMeshConnectHealth();

  void ScheduleStartMediaAsOfferer(const std::string& call_id, const std::string& peer_identity);
  void ScheduleStartMediaAsAnswerer(const std::string& call_id, const std::string& peer_identity);

  /** The doorway accepted an inbound bundle for `hello.call_id`: bind its peer, return its callbacks (calls owner). */
  LivePairCallbacks AcceptInbound(const LiveInboundHello& hello);

  // --- The 1:1 path's timings (pinned by live_timing_pins_test; live-sessions S4c names them where tests reach them) ---
  /** B44: a failed attempt waits this long for the peer's inbound hello already under way. */
  static constexpr std::chrono::milliseconds kInboundRecoveryGrace{3000};
  /** A call with no media yet is a connect timeout after this: the answerer waits for the offerer's dial and its
   *  retries (about 60 s, H013's hold) — the chrome stays aligned with it. */
  static constexpr int64_t kMeshConnectTimeoutMs = 75000;
  /** A circuit reservation (StartReserve's 15 s lease) is renewed this often, so one lease overlaps the next. */
  static constexpr int kReserveRenewIntervalMs = 10000;

  /** Shrink the peer-reach direct-dial budget for gtests (0 = production default). */
  void SetDialWaitBudgetMsForTest(int budget_ms);
  /** Tests: the answerer's wait for the caller's circuit (kCallAnswererAwaitHoldMs). */
  void SetAnswererAwaitHoldMsForTest(int64_t hold_ms) { answerer_await_hold_ms_ = hold_ms; }
  void SetReserveRenewIntervalMsForTest(int interval_ms) { reserve_renew_interval_ms_ = interval_ms; }
  /** Retry delay between re-anchor attempts while reconnecting (production 2 s). */
  void SetReanchorRetryMsForTest(int delay_ms) { pair_.SetReanchorRetryForTest(std::chrono::milliseconds(delay_ms)); }
  /** Test: the TX-only grace expired now (skips the 15 s / 80-frame gate). */
  void EscalateTxOnlyForTest(const std::string& call_id) {
    pair_.NoteTxOnlyEscalated();
    Step(LivePathEvent::NeverHeard, call_id, media_peer_identity_);
  }
  /**
   * k5: the device's network changed (calls owner). Links are being re-validated — Amp evicts the
   * dead ones within ~2 s — so once that settles a reconnecting call re-anchors at once, and a
   * relayed call starts its direct-upgrade punches over (the new network may be punchable).
   */
  void OnLocalNetworkChanged();
  /** The 1:1 peer's quiet changed (its tile reads "Reconnecting…", or no longer): what the device shows changed. */
  void OnPeerQuietChanged();
  /**
   * Calls' answers to live's policy port (live-sessions S4): the call's pair path policy (k6: both mobility classes,
   * K013) is its `PathPolicy`. Unset → the default policy (Stationary pair: punch, upgrade, relay standby). Outlives
   * this path.
   */
  void SetLivePolicy(const ILivePolicy* policy);
  /** H013: the relays the call's answerer advertised in its CallAccept (the caller's reach tries them first). */
  using AdvertisedRelaysProvider = std::function<std::vector<std::string>(const std::string& call_id)>;
  void SetAdvertisedRelaysProvider(AdvertisedRelaysProvider provider) { advertised_relays_ = std::move(provider); }
  /**
   * H013: the caller of `call_id` stopped trying to reach us. An answerer still waiting for its circuit
   * stops too (ConnectFailed, as at its own limit); anything else ignores it.
   */
  void OnPeerGaveUpReaching(const std::string& call_id);
  /** Where the path reports its events (its parent binds it); its timers are delayed events. */
  void SetOutbox(OwnerOutbox<DirectPathEvent> outbox);
  /** Where this path reports to the calls it serves (events up; V055). */
  void SetReports(OwnerOutbox<DirectReport> reports) { reports_ = std::move(reports); }
  /** An event it reported, back from the calls owner's queue. */
  void Handle(DirectPathEvent& event);
  /** k6: a mobility class of the call flipped (calls owner): upgrade punches follow the new policy. */
  void OnPathPolicyChanged(const std::string& call_id);
  /** Wait after a network change before re-anchoring (production 2.5 s). */
  void SetNetworkSettleMsForTest(int delay_ms) { pair_.SetNetworkSettleForTest(std::chrono::milliseconds(delay_ms)); }
  /** Every relay-standby attempt after this delay (0 = production 5 s / 20 s / 60 s). */
  void SetRelayStandbyDelayMsForTest(int delay_ms) { pair_.SetStandbyWaitForTest(std::chrono::milliseconds(delay_ms)); }
  /** Every direct-upgrade attempt after this delay (0 = production 3 s / 20 s / 60 s). */
  void SetDirectUpgradeDelayMsForTest(int delay_ms) {
    pair_.SetUpgradeWaitForTest(std::chrono::milliseconds(delay_ms));
  }
  /** Test-only (calls owner): what the reach loop last settled on — may differ from the bound link. */
  void SetReachLinkForTest(LivePairLink link) { reach_link_ = link; }
  /** Shrink per-attempt ConnectAsync timeout (and watchdog margin) for gtests (0 = production default). */
  void SetConnectAttemptTimeoutMsForTest(int timeout_ms);

  /**
   * SoftMigrate: close 1:1 call-media stream without MediaEngine::Stop so SFU capture continues.
   * Prefer ReleaseDirectTransport(token) when a MediaSeat is wired.
   */
  void ReleaseDirectTransport();
  /** V036 Phase 3: token-gated SoftMigrate release (no-op when token not bound). */
  void ReleaseDirectTransport(const LiveMediaClaim::Token& token);
  /** The call's media starts the 1:1 connect (offerer / answerer). */
  void ScheduleDirectStart(const std::string& call_id, const std::string& peer_identity, bool offerer);

  /**
   * Engine Stop — **seat teardown hook only** when MediaSeat is wired (V036).
   * CallSessionManager Leave/Accept must use seat.Release, not this. Calls owner (every stop reaches here
   * through the owner's events).
   */
  void StopMeshMedia(const std::string& call_id);
  /**
   * CallAccept/Invite taught PeerId→relay: (works for non-contacts). Rebind deferred inbound
   * on_audio stream_id when it matches the pending inbound PeerId.
   */
  void NotePeerIdRelayMapping(const std::string& peer_id, const std::string& relay_identity);

  /**
   * Abort in-flight Connect (`AbortConnectSequence` + connect Shutdown + Detach); late Connect callbacks no-op on
   * sequence. Must run before destroying this bridge / transport / mesh host. The abort is synchronous; `timeout_ms` is
   * accepted for existing callers and unused. Anything armed completes on cancel.
   */
  void PrepareForTeardown(int timeout_ms = 0);
  void DetachReach();
  void AttachReach(const CallDirectPathDeps& deps);
  CallDirectPathStatus Status() const;

  /** True while an async Connect sequence is in flight (shutdown measurement). */
  bool IsConnectWorkerInflight() const { return pair_.InFlight(); }

  /** Keep dial/circuit pointers valid when ConversationsHub rewires deps (the mobile listen sync). */
  void SetReachDeps(mesh::PeerReachPorts reach);
  /** Fire-and-forget bootstrap seed warm (CallStack::WarmBootstrapSeedSessions). */
  /** The connect sequence's Diag-line probe (calls owner); empty clears it. */
  void SetConnectDiagProbe(LiveConnectEnvProbe probe);
  void SetSeedWarm(std::function<void()> warm);
  /** Both roles: park circuit reserve on org seed (CallStack::ReserveOnBootstrapSeeds). */
  void SetSeedReserve(std::function<void()> reserve);
  /**
   * Await at least one bootstrap/directory seed Connected before circuit/punch
   * (MeshConnectivity rendezvous EnsureBootstrapSeedParkedAsync). Forwarded to PeerReachCoordinator.
   */
  void SetSeedParkAwait(mesh::PeerReachCoordinator::SeedParkAwait park);

  void SetDirectArmingPorts(CallDirectArmingPorts ports);
  /** V036 exclusive media epoch — Stack installs; Bridge must not hold LiveMediaClaim*. */
  void SetSeatPorts(CallDirectSeatPorts ports);

  /** Last successful 1:1 reach mode: direct | punched | circuit (empty before connect). */
  std::string MediaPathKind() const;
  /** The active 1:1 call-media link's figures (unavailable when no direct call is bound). */
  LiveLinkCounters MediaLinkCounters() const;

  /** One step of the session's path (LS009 machine 2) for `event`, and what this path does on it (calls owner). */
  LivePathDecision Step(LivePathEvent event, const std::string& call_id = {}, const std::string& peer_identity = {});
  /** The product arms the 1:1 path (its Status, until LS009 change 8 lands in 5c): asked before a connect. */
  bool DirectArmed() const;
  /** The session's path now (its pair transport). */
  const LiveSessionPath& Path() const { return session_.Path(); }

private:
  Roe<void> BeginSession(const std::string& call_id, const std::string& peer_identity, bool offerer);
  // Start steps (each runs as its own event).
  void RunOffererStart(const std::string& call_id, const std::string& peer_identity);
  void RunAnswererStart(const std::string& call_id, const std::string& peer_identity);
  // BeginSession steps.
  void ResetDirectSessionState(const std::string& call_id, const std::string& peer_identity, bool offerer);
  /** Stop the prior engine session / connect; true when an inbound direct stream is kept. */
  bool StopPriorDirectAttempt(bool offerer);
  void ParkOnBootstrapSeed();
  Roe<void> StartDirectEngine(const std::string& call_id);
  void StartDirectConnect(const std::string& call_id, const std::string& peer_identity, bool offerer,
                          uint32_t media_epoch, const ByteVector& media_key);
  Roe<void> StartMediaAsOfferer(const std::string& call_id, const std::string& peer_identity);
  Roe<void> StartMediaAsAnswerer(const std::string& call_id, const std::string& peer_identity);
  /** Link to reach for this session's Connect (call roster → mesh keys, offerer → Reach). */
  /** The pair's intent for a reach of `keys` (the peer's relays, the answerer's hold): live builds the request. */
  LivePairIntent IntentFor(const std::string& call_id, std::vector<std::string> keys, bool offerer) const;
  /** The connect's intent: the peer's keys and its account alias, and a TX-only restart's insistence (taken once). */
  LivePairIntent ConnectIntent(const LivePairConnectParams& params);
  /** The pair's path policy and H013 advertised relays on a reach for the call (first connect and re-anchor). */
  /** Call-side reactions to the connect sequence (media key resend, path label, commit / fail). */
  LivePairConnectHooks MakeConnectHooks(const std::string& call_id);
  /**
   * The 1:1 connect gave up: chrome ConnectFailed + Direct Idle, the peer told (H013); optionally StopMeshMedia
   * (zombie TX / teardown). `kind` says what the screen tells of it (ConnectTimeout: its own failed page).
   */
  void SurfaceConnectFailed(const std::string& call_id, const std::string& err, bool stop_media,
                            CallMediaErrorKind kind = CallMediaErrorKind::Other);
  /**
   * K014: the connected call lost its media for good (LiveTransportErr::Dropped, the health backstop). It stays
   * open, failed — the screen says "Call dropped" and closes it — but none of a connect failure's bookkeeping
   * runs: no ConnectFailed, no "couldn't connect", the peer is not told we gave up reaching it.
   */
  void SurfaceDropped(const std::string& call_id, const std::string& reason);
  /** A failed call's media goes (reach aborted; the engine stopped when `stop_media`); the call stays open. */
  void StopFailedMedia(const std::string& call_id, bool stop_media);
  /**
   * Bump the send generation (gates 1:1 TX) and abort the connect sequence (timers, pending reach, InFlight cleared).
   */
  void AbortConnectSequence();
  Roe<ByteVector> LoadActiveMediaKey(const std::string& call_id) const;
  /** Direct stream up: mark media connected when capture is live, always advance lifecycle/chrome. */
  void CommitDirectConnected(const std::string& call_id);
  /**
   * The connect sequence gave up (DecideConnectFailure): commit if the peer's redial restored direct
   * media, hold one short grace for its hello in progress (B44), else fail: a 1:1 call ends on it (LS009 change 1).
   */
  void FailUnlessDirectRecovered(const std::string& call_id, const std::string& err, bool grace_used = false);
  /** UI: map an accepted inbound bundle's mesh PeerId to the roster identity / mixer stream. */
  void BindInboundPeer(const std::string& call_id, const std::string& inbound_peer_id);
  /** Callbacks for one bundle (either direction). fixed_stream 0 = inbound identity binding. */
  /** `inbound_peer_id`: the PeerId of an inbound leg (its first opened frame is an arrival, V070 3); empty: ours. */
  LivePairCallbacks MakeBundleCallbacks(const std::string& call_id, uint32_t fixed_stream, const char* label,
                                        const std::string& inbound_peer_id = {});
  /**
   * V070 3/4: who arrived on a leg from `peer_id`: its mapped account, else — when our account's devices are known —
   * the call's sole remote; none for a device of our own account (a sibling's leg is never the accept), nor for an
   * unmapped PeerId while our devices are not known (fail closed: the CallAccept decides).
   */
  std::optional<std::string> ArrivalIdentity(const std::string& call_id, const std::string& peer_id);
  void OnKeyProven(const std::string& call_id, const std::string& peer_id);
  void OnNoteIn(const std::string& call_id, const std::string& peer_id, const std::vector<uint8_t>& note);
  /** V070 3: the callee sends its accept on the leg once the leg is up (once per session). */
  void SendAcceptOnLeg(const std::string& call_id);
  /** UI: a bundle closed / failed — ignore during SoftMigrate / SFU attach, else ConnectFailed. */
  void OnBundleFailed(const std::string& call_id, const std::string& reason, LiveTransportErr code);
  /** k4: the transport lost the call's last path — Reconnecting, unless the call is moving onto the hop. */
  void OnPathLost(const std::string& call_id);
  /** K014: the peer said `bye` — report it up; the call's end comes from its call_leave. */
  void OnPeerEnded(const std::string& call_id);
  /**
   * The 1:1 stream ended (failed / lost): true when that is the call moving onto (or carried by) the
   * hop, or not this engine's call — handled here; false when the call has no other path.
   */
  bool YieldsToHop(const std::string& call_id, const std::string& reason, bool soft_close, bool direct_ready);
  /** The call this path serves is closed (or gone) on this device: its media stops for good. */
  bool CallOverHere() const;
  using ReceiveGate = LivePairPath::ReceiveGate;
  void RebindInboundStream(const std::string& call_id);
  void ReleaseDirectTransportBody();
  /** NAT dogfood: dialable "direct" with TX-only → force circuit ensure + re-dial. */
  void MaybeEscalateTxOnlyDirect();
  void EscalateTxOnlyViaCircuit(const std::string& call_id, const std::string& peer);
  /** The path moved from `prev` on `event`: the health timer follows the state. */
  void OnPathChanged(const LiveSessionPath& prev, LivePathEvent event, const std::string& call_id);
  LivePathFacts PathFacts(const std::string& call_id, const std::string& peer_identity);
  /** Arm health / TX-only / connect-timeout timer (pm3). */
  void ArmDirectHealthTimer();
  void CancelDirectHealthTimer();
  /** Renew relay reservations (15 s lease) while a media session is connecting / live (k2). */
  /** Direct transport has a leg in MediaReady (not merely a bundle in hello / AwaitingMedia). */
  bool DirectMediaReady() const;
  void ArmReserveRenewal();
  void CancelReserveRenewal();
  void OnReserveRenewFire();
  /** k3: while Live on a relayed path, punch for a direct link a few times (offerer drives). */
  /** The pair's facts its path manager arms an upgrade or a standby on (the leg's path, the offerer, the reach). */
  LivePairPath::Facts PathFacts(const std::string& call_id);
  /** The path manager's timers, back from the queue. */
  void HandlePathEvent(const LivePairPathEvent& event);
  void ArmDirectUpgrade(const std::string& call_id);
  void ScheduleDirectUpgrade();
  void CancelDirectUpgrade();
  void OnDirectUpgradeFire();
  /**
   * k6 (K003): a call Live on a direct / punched path keeps a relayed standby (offerer drives, when
   * the pair policy wants one): a circuit under the call, added with `path_add`. Best-effort — the
   * relay may refuse; retried a few times.
   */
  void ArmRelayStandby(const std::string& call_id);
  void ScheduleRelayStandby();
  void CancelRelayStandby();
  void OnRelayStandbyFire();
  /** k3-4: TX-only restart (Detach + BeginSession via circuit) — the fallback when the call cannot move. */
  void EscalateBreakBeforeMake(const std::string& call_id, const std::string& peer);
  void RestartAfterEscalate(const std::string& call_id, const std::string& peer);
  void CancelEscalateReach();
  /**
   * V070 2: the callee dials the caller at its accept, beside its wait (H013 as it is): a reach to the PeerId and the
   * relays the invite gave, under this pair's policy. Its link is what the wait settles on; a dial that cannot reach
   * the caller (a released one is not parked) leaves the wait for the caller's dial on `accept_in`.
   */
  void DialCallerAtAccept(const std::string& call_id, const std::string& peer_identity);
  void CancelAnswererDial();
  /** k4: the offerer reaches the peer again and migrates the call onto that link (retries). */
  void ScheduleReanchor(LivePairPath::ReanchorWhen when);
  void Reanchor(const std::string& call_id);
  void CancelReanchor();
  /** k6: the transport's own relayed → direct move follows the pair policy (anchor = stay). */
  void ApplyPathPolicyToTransport(const std::string& call_id);
  LivePathPolicy PathPolicyFor(const std::string& call_id) const {
    return live_policy_ ? live_policy_->PathPolicy(call_id) : LivePathPolicy{};
  }
  /** Amp PeerId for a call roster key (account: → PeerId); unchanged otherwise. */
  std::string ReachPeerIdFor(const std::string& key);
  /** `call_id`'s `CallMedia`; null (quietly) for a call not admitted here. */
  CallMedia* CallMediaFor(const std::string& call_id);
  /** The group path carries `call_id`'s media now (its coordinator says so). */
  bool HopAttachedFor(const std::string& call_id);
  /** Media flows on the call's path: this path's stream committed connected, or the hop carries it. */
  bool MediaConnected(const std::string& call_id);
  /** Stop the engine through this call's `CallMedia` (V057: a path never stops it itself). */
  void StopOwnEngine(const char* why);
  /** `call_id` is this path's call; else logs `what` and says no (a mis-routed call). */
  bool ForThisCall(const std::string& call_id, const char* what) const;
  /** The call peer's mesh PeerId for reach / circuit / upgrade (never a local dial alias). */
  std::string CallPeerMeshId();
  void OnDirectHealthTimerFire();

  /** The one call this path serves. */
  const std::string call_id_;
  /** What the path asks the device (queries only; what it tells goes up as DirectReport, V057 2). */
  CallDirectPathQueries& host_;
  const ICallSessionReader& sessions_;
  ICallMediaKeyStore& media_keys_;
  /** The call's live session (CallMedia's, outliving this path): it holds the pair path this path opens (S5c). */
  LiveSession& session_;
  /** This call's handle on the engine (V057): whether it runs this call, and the data plane. */
  std::shared_ptr<LiveEngineHandle> engine_;
  ILiveTransport& direct_;
  /** Monotonic ms that count a suspend (the constructor says which waits). */
  const pp::adp::Clock& clock_;
  /** Monotonic ms for short waits (steady_clock in the product); read on I/O threads too. */
  const pp::adp::Clock& wait_clock_;
  CallDirectArmingPorts arming_;
  OwnerOutbox<DirectReport> reports_;
  CallDirectSeatPorts seat_;
  std::function<void()> seed_warm_;
  std::function<void()> seed_reserve_;
  /** Peer link establishment (reach loop); owns no call state. */
  mesh::PeerReachCoordinator reach_;
  /**
   * The call's pair path (live's LivePairPath, held by the call's live session since S5c, which this path opens on its
   * transport and reach; the pair leg and the pair path manager of live-sessions S4c, folded in S5b): connect
   * attempts (reach + bundle open, watchdog, retry), the upgrade's and the standby's schedules, the re-anchor's, the
   * TX-only escalation's once — each asking the policy (calls' unless set). It owns no call state: this path acts on
   * what it reports (the reach, the migration, the standby's add).
   */
  LivePairPath& pair_;
  /** Link kind the last successful reach settled on (calls owner). */
  LivePairLink reach_link_;
  /** Next connect sequence must insist on a relayed link (TX-only escalate). */
  bool force_circuit_ensure_ = false;
  bool session_offerer_ = false;
  int64_t direct_connected_at_ms_ = 0;
  /** K014: when the health tick first saw the connected stream gone (on `clock_`; 0: not gone). */
  int64_t stream_gone_since_ms_ = 0;
  /** K014: the peer said `bye` this session. */
  bool peer_ended_ = false;
  /** V070 3: this session's accept went on the leg. */
  bool accept_on_leg_sent_ = false;

  std::string media_peer_identity_;
  /** The peer whose link the pair keeps for the call's control after its media went to the relay (LS009 change 4). */
  std::string control_peer_;
  /** Inbound hello PeerId while stream_id deferred (non-contact / pre-Accept). */
  std::string inbound_deferred_peer_id_;
  /**
   * How this path's media failed (a 1:1 call ends on it, a group's leg waits for its relay): later failures and the
   * peer's give-up find it failed already. None: it has not.
   */
  enum class MediaFailure : uint8_t { None, ConnectFailed, Dropped };
  MediaFailure media_failure_ = MediaFailure::None;
  bool mesh_connect_missing_mic_ = false;
  /**
   * Outcome of the seed parks for the current connect (SeedParkOutcome). Written on the park's
   * completion thread, which may outlive this bridge; read by the UI state snapshot.
   */
  struct SeedParkState {
    std::atomic<bool> unreachable{false};
    std::atomic<uint64_t> epoch{0}; // bumped by ClearMediaFailure
  };
  std::shared_ptr<SeedParkState> seed_park_state_ = std::make_shared<SeedParkState>();
  /** Bumped by AbortConnectSequence; the StartDuplex send fn drops TX from an older generation. */
  std::atomic<uint64_t> connect_generation_{0};
  OwnerOutbox<DirectPathEvent> outbox_;
  /** Steps waiting for a result from another thread (reach / upgrade / standby / migrate answers). */
  OwnerSteps steps_;
  /**
   * The callback to hand an async API: it only reports its result (any thread); `step` runs with it
   * on the owner, as the path's next event.
   */
  /** Work issued under `epoch` is still current: the path has not superseded it since (LS009's epoch rule). */
  bool Current(uint64_t epoch) const { return epoch == session_.PathEpoch(); }
  /** The session's path as the pair sees it: its own when the pair is the transport (or stopped), else Idle. */
  LiveSessionPath PairPath() const;
  /** One step of the 1:1 peer's V067 clock (LS009 change 6), on the health tick. */
  void StepPeerLiveness();
  template <typename T>
  std::function<void(T)> OnOwner(std::function<void(T)> step) {
    const uint64_t id = steps_.StoreFor<T>(std::move(step));
    return [outbox = outbox_, id, epoch = session_.PathEpoch()](T value) {
      outbox.Emit(direct_event::StepReady{OwnerStepReady{id, std::make_shared<std::any>(std::move(value))}, epoch});
    };
  }
  void OnPathChanged(const std::string& call_id, LiveLinkKind kind);
  uint64_t direct_health_timer_id_ = 0;
  uint64_t reserve_renew_timer_id_ = 0;
  LivePairReachId standby_reach_id_ = 0;
  /** k3-4: circuit being built under a TX-only call (0 = none). */
  LivePairReachId escalate_reach_id_ = 0;
  LivePairReachId reanchor_reach_id_ = 0;
  /** V070 2: the callee's dial at its accept (0 = none). */
  LivePairReachId answerer_dial_reach_id_ = 0;
  const ILivePolicy* live_policy_ = nullptr;
  AdvertisedRelaysProvider advertised_relays_;
  int64_t answerer_await_hold_ms_ = kCallAnswererAwaitHoldMs;
  /** Inside the 15 s StartReserve lease so consecutive leases overlap. */
  int reserve_renew_interval_ms_ = kReserveRenewIntervalMs;
  std::atomic<uint32_t> audio_seq_{0};
  /** The sender instance of audio_seq_'s numbering: drawn anew whenever it restarts (A029 H2 media frame nonce). */
  std::atomic<uint64_t> audio_instance_{0};
  /** What 1:1 receive reads on the transport's I/O thread; the owner publishes it. */
  /** The pair leg's receive gate: what the 1:1 frames on the transport's I/O read of this path. */
  std::shared_ptr<ReceiveGate> receive_ = std::make_shared<ReceiveGate>();
};

} // namespace pp::calls
