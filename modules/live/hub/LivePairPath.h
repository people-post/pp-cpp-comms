#pragma once

#include "live/hub/LiveDataPlane.h"

#include "amp/L1/Clock.h"
#include "live/types/ILiveTransport.h"
#include "live/hub/LiveConnectDiag.h"
#include "live/hub/LiveEngineHandle.h"
#include "live/hub/LiveEvents.h"
#include "live/hub/ILivePolicy.h"
#include "live/hub/LivePairEvents.h"
#include "live/LiveIds.h"
#include "live/LivePairPathLogic.h"
#include "live/LivePairReach.h"
#include "live/hub/LivePairReachDeps.h"
#include "mesh/reach/PeerReachCoordinator.h"
#include "common/runtime/OwnerOutbox.h"

#include "common/Module.h"

#include <atomic>
#include <cstdint>
#include <chrono>
#include <vector>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include "live/types/Names.h"

namespace pp::live {

/** What a pair path reports to itself (its timers, through its owner's outbox; the owner hands each back). */
namespace live_pair_path_event {
/** The next punch for a direct link came due (k3). */
struct UpgradeDue {};
/** The next ask for a relayed standby came due (K003). */
struct StandbyDue {};
/** The next re-anchor came due (k4, K014). */
struct ReanchorDue {};
} // namespace live_pair_path_event

using LivePairPathEvent =
    std::variant<live_pair_path_event::UpgradeDue, live_pair_path_event::StandbyDue, live_pair_path_event::ReanchorDue>;

struct LivePairConnectHooks {
  /** Link settled for an attempt. */
  std::function<void(LivePairLink link)> on_link;
  /**
   * Sequence ended on its own: ok = bundle MediaReady, error = the last attempt's code (attempts
   * exhausted), or the peer reach's wrapped (`WrapReachFailure`). Runs as its own event; skipped
   * when Abort / Start ran after the sequence ended. Never runs for Abort.
   */
  std::function<void(LiveTransportRoe result)> on_finished;
};

/**
 * A session's pair path (live-sessions LS003 3, DESIGN § Components: Path): its way to one participant over a pair
 * link (direct, punched or circuit-relayed), owning its link's connect sequence, its streams' receive side and its
 * recovery (the pair leg and the pair path manager, folded in S5b), asking the product's `ILivePolicy`
 * at each choice —
 *
 * - **the connect sequence:** per attempt, reach a link (PeerReachCoordinator) then open the bundle on it
 *   (ILiveTransport::ConnectAsync), with a per-attempt watchdog and up to kConnectAttempts retries; a failed
 *   attempt that ran on a reused or dead link asks the next reach for a fresh link; the Diag channel's connect
 *   lines (LiveConnectDiag). Its timers, reach and bundle results come back through its connect outbox as
 *   `ConnectEvent`s, handled by `Handle`;
 * - **the receive side** on the transport's I/O (`Receive`, through a `ReceiveGate` the owner sets);
 * - **the upgrade (k3):** a relayed pair punches for a direct link — whether is the pair's `PathPolicy`
 *   (`upgrade_to_direct`: never for a Mobile pair, K013), how often its `Recovery(LiveLoss::PairDirect)`;
 * - **the standby (K003):** a direct pair asks a relayed standby — whether is `PathPolicy` (`want_relay_standby`), how
 *   often `Recovery(LiveLoss::PairStandby)`;
 * - **the re-anchor (k4, K012, K014):** a pair that lost its last path reaches its peer again, at once, a while after
 *   a network change, and again after each miss — `Recovery(LiveLoss::PairPath)`;
 * - **the TX-only escalation (k3-4):** once per session;
 * - **the reach itself:** it owns the pair's reach (the mesh's PeerReachCoordinator) over what its product hands it
 *   (`LivePairReachDeps`), and is the only one to call it: a connect's, a reach beside it, the punch, the path forgotten
 *   or released, and whether a connect found no bootstrap seed.
 *
 * Knows the bundle protocol, not the product: what each attempt does (the reach, the migration, the standby's add)
 * and the pair's facts (the offerer, the planner's phase) are its owner's — today calls' 1:1 path, which drives it and
 * acts on what it reports. The bundle itself runs on the mesh's io lane under the link coordinator's lock
 * (domain/transport), and the link's own failover and quiet rebind are the coordinator's, unchanged. Outbound only:
 * inbound hellos are the device's doorway's (LiveDoorway, V056).
 *
 * Threading: passive, on the owner (`kMediaSessionsOwner`, LS006): its timers are delayed events through its owner's
 * outboxes, which the owner hands back (`Handle`, `OnUpgradeDue`, `OnStandbyDue`, `OnReanchorDue`). Other threads read
 * what its owner publishes, never the path itself.
 */
class LivePairPath : public Module {
public:
  /**
   * `policy` outlives the path (the session's product; `SetPolicy` replaces it), and so do the transport and what
   * `reach` names (until `SetReach` replaces it). `wait_clock` times the seed park (a short wait that spans no
   * suspend); it is read on the park's thread and outlives the park.
   */
  LivePairPath(LiveSessionId session, const ILivePolicy& policy, ILiveTransport& transport,
               const LivePairReachDeps& reach, const pp::adp::Clock& wait_clock);

  /** A peer reach that found no link, as this layer's code (a coded failure: wrap the child). */
  static LiveTransportFailure WrapReachFailure(const mesh::PeerReachCoordinator::Failure& child);
  ~LivePairPath() override;

  LivePairPath(const LivePairPath&) = delete;
  LivePairPath& operator=(const LivePairPath&) = delete;

  /**
   * Aborts any sequence in flight, then starts a new one under the session's path `epoch` (a fresh one: the session
   * bumps it for each connect). After Shutdown: fails the callbacks. The connect's reach is built here from `intent`
   * and the pair's path policy (`ILivePolicy::PathPolicy`; calls-through-live CT001), as `MeshReachRequest` builds it
   * for `LivePairReachCase::Connect`; `params` go to the transport as they are.
   */
  void Start(LivePairConnectParams params, LivePairCallbacks callbacks, const LivePairIntent& intent,
             LivePairConnectHooks hooks, uint64_t epoch);

  /**
   * Reach the peer for `reach_case` beside the connect sequence (an answerer's dial, a standby, a re-anchor, a TX-only
   * escalation), built from `intent` and the pair's path policy. `done` runs once (see `LivePairReachDone`); the id
   * cancels it. The owner keeps the id and drops a late `done` it no longer waits for.
   */
  LivePairReachId Reach(LivePairReachCase reach_case, const LivePairIntent& intent, LivePairReachDone done);
  /** Cancel a reach `Reach` returned (0, or one already done: nothing). Its `done` runs inline, `Aborted`. */
  void CancelReach(LivePairReachId id);

  // --- The pair's reach ---------------------------------------------------------------------------------------------
  /**
   * What the pair reaches through now (the mesh rewired, stopped: empty). On the same lane a reach in flight goes on
   * with it; on another, or none, it fails.
   */
  void SetReach(const LivePairReachDeps& reach);
  /** A relay circuit can be built (whether one would succeed is the reach's to find). */
  bool HasCircuitReach() const { return reach_.HasCircuitReach(); }
  /** The link to `peer_key` rides a relay (a circuit hop is registered for it). */
  bool OnRelayHop(const std::string& peer_key) const { return reach_.HasRelayHop(peer_key); }
  /**
   * The key to dial a peer known both by `alias` (its account) and by its mesh `peer_id`: the peer id, whose link is the
   * real one, unless only the alias can be dialled.
   */
  std::string DialKeyFor(const std::string& alias, const std::string& peer_id) {
    return reach_.PreferDialKey(alias, peer_id);
  }
  /**
   * The upgrade's attempt (k3): punch toward `peer_key` with the circuit's relay as introducer. `done` runs once, on the
   * reach's lane or inline (the owner posts it home): ok once a direct link is connected, and the pair moves onto it by
   * itself.
   */
  void PunchForDirect(const std::string& peer_key, std::function<void(LiveTransportRoe)> done);
  /** The way to `peer_key` was no good (one-way media): its relay hop and backoff go, the next reach starts afresh. */
  void ForgetPath(const std::string& peer_key) { reach_.ForgetPath(peer_key); }
  /** Stop dialling `peer_key`; a connected link stays. */
  void AbandonDial(const std::string& peer_key) { reach_.AbandonDial(peer_key); }
  /** The pair needs no link to `peer_key` any more: its dial stops, its relay hop goes. */
  void ReleasePeer(const std::string& peer_key) { reach_.ReleasePeer(peer_key); }
  /** Stop every circuit and punch being built. The device's circuit reach is one: this stops other owners' too. */
  void AbortCircuitAttempts() { reach_.AbortCircuitAttempts(); }
  /**
   * A seed park of this connect ran to its deadline: no bootstrap seed was reachable (a VPN or firewall dropping UDP;
   * `SeedParkOutcome`). Any thread.
   */
  bool SeedUnreachable() const { return seed_park_->unreachable.load(std::memory_order_acquire); }
  /** A new connect is judged afresh: a park still out from an earlier one says nothing about it. */
  void ClearSeedOutcome();

  /**
   * Invalidates the sequence, cancels timers and the pending reach, clears InFlight. Completes nothing (the caller
   * initiated it — the cancel / abort contract).
   */
  void Abort();
  /** Abort and refuse later Starts. */
  void Shutdown();

  /** Where its connect sequence's events go (the bridge wraps them). */
  void SetConnectOutbox(OwnerOutbox<ConnectEvent> outbox);
  /** Where its timers go (the owner hands each back). */
  void SetOutbox(OwnerOutbox<LivePairPathEvent> outbox) { outbox_ = std::move(outbox); }
  /** One of its own events, back on the owner. */
  void Handle(ConnectEvent& event);

  bool InFlight() const { return inflight_; }

  /** Per-attempt ConnectAsync timeout (<= 0 = production default). */
  void SetAttemptTimeoutMsForTest(int timeout_ms);
  /** The reach's direct dial budget (<= 0 = production default). */
  void SetDialBudgetMsForTest(int budget_ms) { reach_.SetDialBudgetMsForTest(budget_ms); }

  // --- The receive side (the transport's I/O) --------------------------------------------------
  /**
   * What the pair's frames on the transport's I/O read of the owner: atomics the owner sets, never owner state
   * (DESIGN § Threads rules 1–2). Shared by the bundle's media callback and the owner.
   */
  struct ReceiveGate {
    /** Cleared when the owner's path goes: frames still in flight on I/O drop. */
    std::atomic<bool> open{true};
    /** The peer's stream for the engine; 0 = not bound yet (the peer's identity is not known yet). */
    std::atomic<uint32_t> remote_stream{0};
    /** `wait_clock` ms before which I/O does not ask for another bind (one in flight / just failed). */
    std::atomic<int64_t> rebind_not_before_ms{0};
    /** When the peer's last frame came to the engine (on `wait_clock`; 0: none): its liveness clock reads it (V067). */
    std::atomic<int64_t> last_frame_ms{0};
    /** The session's media rides its relay seat now (its relay path writes it); null: none. Set before traffic. */
    std::shared_ptr<const std::atomic<bool>> relay_carries_media;
    /** The session's data track (traffic-classes TC009); null: none. Set before traffic. */
    std::shared_ptr<LiveDataPlane> data;
  };
  /**
   * Transport I/O: hand one of the pair's frames to the session's engine (thread-safe), as `fixed_stream` when the
   * bundle knows its peer (outbound) or the gate's bound stream; dropped while the gate is shut, the engine runs
   * another session, or the relay seat carries the media. An unbound stream asks the owner to bind it
   * (`unbound`, at most every 250 ms). A data channel's frame goes to the gate's data track instead: never to the
   * engine, and it marks no one heard (V067 is audio's and video's).
   */
  static void Receive(ReceiveGate& gate, LiveEngineHandle& engine, const OwnerOutbox<LivePairStreamUnbound>& unbound,
                      const pp::adp::Clock& wait_clock, const std::string& session_id, uint32_t fixed_stream,
                      uint8_t channel, const LiveFrameInfo& info, const std::vector<uint8_t>& payload);

  void SetPolicy(const ILivePolicy& policy) { policy_ = &policy; }
  /** The pair's transport (the session's data track sends on it while the pair carries the session). */
  ILiveTransport& Transport() const { return transport_; }
  /** The pair's path policy for the session (`ILivePolicy::PathPolicy`). */
  LivePathPolicy PathPolicy() const { return policy_->PathPolicy(session_); }

  /**
   * The pair's facts an upgrade or standby is armed on (its owner's: the leg and the planner). `has_session`: the ask
   * names a session; `same_session`: this one (what is armed counts only for it).
   */
  struct Facts {
    bool offerer = false;
    bool has_session = false;
    bool same_session = false;
    bool on_relay = false;
  };

  // --- The upgrade (k3) ---------------------------------------------------------------------------------------------
  /** The pair should start punching for a direct link now (k3; the policy's `upgrade_to_direct`, none running). */
  bool MayArmUpgrade(const Facts& facts) const;
  /** Start the punches: armed, no attempt yet, the first one after the policy's first wait. */
  void StartUpgrade();
  /** Schedule the next punch; false: the attempts ran out (the pair stays on the relay). */
  bool ScheduleUpgrade();
  /** The schedule's timer goes; it stays armed (an armed schedule's next step is its owner's). */
  void CancelUpgradeTimer() { outbox_.Cancel(upgrade_timer_); }
  void DisarmUpgrade() { upgrade_armed_ = false; }
  bool UpgradeArmed() const { return upgrade_armed_; }
  /** The punch's time came: true when its timer was current (the owner punches, or disarms). */
  bool OnUpgradeDue();
  /** A punch starts; its number. */
  int BeginUpgradeAttempt() { return ++upgrade_attempt_; }

  // --- The relayed standby (K003) ----------------------------------------------------------------------------------
  /** The pair should start asking for a relayed standby now (K003; the policy's `want_relay_standby`, none running). */
  bool MayArmStandby(const Facts& facts) const;
  /** Start the asks: armed, no attempt yet, the first one after the policy's first wait. */
  void StartStandby();
  /** Schedule the next ask; false: the attempts ran out (a lost path re-anchors). */
  bool ScheduleStandby();
  void CancelStandbyTimer() { outbox_.Cancel(standby_timer_); }
  void DisarmStandby() { standby_armed_ = false; }
  bool StandbyArmed() const { return standby_armed_; }
  bool OnStandbyDue();
  int BeginStandbyAttempt() { return ++standby_attempt_; }

  // --- The re-anchor (k4) ------------------------------------------------------------------------------------------
  enum class ReanchorWhen : uint8_t {
    /** The path was lost: reach the peer at once. */
    Now,
    /** The device's network changed: once the links settle (`LiveRecovery::after_network_move`). */
    AfterNetworkMove,
    /** A re-anchor missed: again at the steady pace (`LiveRecovery::steady_retry`). */
    AfterMiss,
  };
  /** Arm a re-anchor `when` (the owner cancels the earlier one, its timer and its reach in flight, first). */
  void ScheduleReanchor(ReanchorWhen when);
  void CancelReanchorTimer() { outbox_.Cancel(reanchor_timer_); }
  void DisarmReanchor() { reanchor_armed_ = false; }
  bool ReanchorArmed() const { return reanchor_armed_; }
  /** The re-anchor's time came: true when its timer is current and it is still armed. */
  bool OnReanchorDue();

  // --- The TX-only escalation (k3-4) --------------------------------------------------------------------------------
  /** Escalated once already this session (a pair escalates once). */
  bool TxOnlyEscalated() const { return tx_only_escalated_; }
  void NoteTxOnlyEscalated() { tx_only_escalated_ = true; }
  void ResetTxOnly() { tx_only_escalated_ = false; }

  // --- Tests: every wait of a schedule this long (0: the policy's) ------------------------------------------------
  void SetUpgradeWaitForTest(std::chrono::milliseconds wait) { upgrade_wait_for_test_ = wait; }
  void SetStandbyWaitForTest(std::chrono::milliseconds wait) { standby_wait_for_test_ = wait; }
  void SetReanchorRetryForTest(std::chrono::milliseconds wait) { reanchor_retry_for_test_ = wait; }
  void SetNetworkSettleForTest(std::chrono::milliseconds wait) { network_settle_for_test_ = wait; }

  /**
   * The wait before attempt `attempt` (from 0) of a schedule that gives up: the first wait, then the backoff each
   * miss earned, then the steady pace; none once the quick attempts are spent and it has no steady pace.
   */
  static std::optional<std::chrono::milliseconds> NextWait(const LiveRecovery& recovery, int attempt);

private:
  /** One connect sequence: the pair bundle to open, and the link to reach for it. */
  struct ConnectRequest {
    LivePairConnectParams params;
    LivePairCallbacks callbacks;
    /** Link for the first attempt; later attempts drop exclude_direct and set fresh_link as needed. */
    mesh::PeerReachRequest reach;
  };
  /**
   * The seed parks' outcome for the current connect. Written on the park's completion thread, which may outlive this
   * path; read by any.
   */
  struct SeedPark {
    std::atomic<bool> unreachable{false};
    std::atomic<uint64_t> epoch{0}; // bumped by ClearSeedOutcome
  };

  /** `epoch` is the running sequence's (and the path is not shut down): an event under it is current. */
  bool Current(uint64_t epoch) const;
  bool MediaReady() const;
  void BeginAttempt(int attempt);
  void OnLinkReady(int attempt, mesh::PeerReachCoordinator::ReachRoe reached);
  void OpenBundle(int attempt);
  void ArmWatchdog(int attempt);
  void OnWatchdog(int attempt);
  void OnAttemptFinished(int attempt, LiveTransportRoe connected);
  void Finish(LiveTransportRoe result);
  void CancelTimers();
  const char* Role() const;
  ILiveTransport& transport_;
  const pp::adp::Clock& wait_clock_;
  mesh::PeerReachCoordinator reach_;
  std::shared_ptr<SeedPark> seed_park_ = std::make_shared<SeedPark>();
  /** The session's path epoch the running sequence was started under (0: none runs). */
  uint64_t epoch_ = 0;
  /** A sequence runs: started, not yet finished or aborted (one connect at a time). */
  bool inflight_ = false;
  std::atomic<bool> shut_down_{false};
  OwnerOutbox<ConnectEvent> connect_outbox_;

  // Calls owner.
  ConnectRequest request_;
  LivePairConnectHooks hooks_;
  mesh::PeerReachId reach_id_ = 0;
  int attempt_current_ = 0;
  bool attempt_reused_link_ = false;
  bool fresh_link_next_ = false;
  OwnerExecutor::TimerId retry_timer_id_ = 0;
  OwnerExecutor::TimerId watchdog_timer_id_ = 0;
  int attempt_timeout_ms_;

  // Diag lines of the sequence (owner). Reset by Start.
  LiveConnectEnvProbe diag_probe_;
  std::chrono::steady_clock::time_point diag_started_;
  int diag_attempts_ = 0;
  mesh::PeerLinkKind diag_kind_ = mesh::PeerLinkKind::Unknown;
  int diag_family_ = 0;
  bool diag_reach_failed_ = false;
  mesh::PeerReachCoordinator::Err diag_reach_err_ = mesh::PeerReachCoordinator::Err::Ok;
  logging::ShareWord diag_why_ = "none";
  LiveConnectEnv DiagEnv() const;
  int64_t DiagMs() const;
  // The recovery.
  PathKeepingInput Keeping(const Facts& facts, bool armed) const;

  const LiveSessionId session_;
  const ILivePolicy* policy_;
  OwnerOutbox<LivePairPathEvent> outbox_;

  bool upgrade_armed_ = false;
  int upgrade_attempt_ = 0;
  pp::OwnerExecutor::TimerId upgrade_timer_ = 0;
  std::chrono::milliseconds upgrade_wait_for_test_{0};

  bool standby_armed_ = false;
  int standby_attempt_ = 0;
  pp::OwnerExecutor::TimerId standby_timer_ = 0;
  std::chrono::milliseconds standby_wait_for_test_{0};

  bool reanchor_armed_ = false;
  pp::OwnerExecutor::TimerId reanchor_timer_ = 0;
  std::chrono::milliseconds reanchor_retry_for_test_{0};
  std::chrono::milliseconds network_settle_for_test_{0};

  bool tx_only_escalated_ = false;
};

} // namespace pp::live
