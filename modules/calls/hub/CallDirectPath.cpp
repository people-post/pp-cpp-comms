#include "calls/hub/CallDirectPath.h"

#include "calls/CallMediaFrameContext.h"
#include "calls/CallControlCodec.h"

#include "live/LivePairPathLogic.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/types/MediaChannel.h"
#include "live/LiveTxOnlyEscalation.h"
#include "live/SeedParkOutcome.h"

#include "core/types/Localized.h"
#include "calls/CallHopAttachLogic.h"
#include "common/runtime/AppRuntime.h"
#include "common/LogText.h"
#include "live/types/MediaSessionsOwner.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <chrono>
#include <thread>
#include <utility>
#include <type_traits>
#include <variant>
#include "calls/types/Names.h"

namespace pp::calls {

CallDirectPath::CallDirectPath(std::string call_id, CallDirectPathQueries& host, const ICallSessionReader& sessions,
                               ICallMediaKeyStore& media_keys, LiveSession& session, ILiveTransport& direct,
                               mesh::PeerReachPorts reach, const pp::adp::Clock& clock,
                               const pp::adp::Clock& wait_clock)
    : call_id_(std::move(call_id)),
      host_(host),
      sessions_(sessions),
      media_keys_(media_keys),
      session_(session),
      engine_(session.Engine()),
      direct_(direct),
      clock_(clock),
      wait_clock_(wait_clock),
      reach_(std::move(reach)),
      pair_(session.OpenPairPath(LivePairPathSpec{&direct, &reach_})) {
  redirectLogger("CallDirectPath");
  receive_->data = session.Data(); // the pair's data frames go to the session's data track (TC009), set before traffic
}

bool CallDirectPath::ForThisCall(const std::string& call_id, const char* what) const {
  if (call_id == call_id_) {
    return true;
  }
  log().warning << what << " for call_id=" << pp::logging::LogId(call_id)
                << " on the path of call_id=" << pp::logging::LogId(call_id_) << " (ignored)";
  return false;
}

LivePairCallbacks CallDirectPath::AcceptInbound(const LiveInboundHello& hello) {
  if (!ForThisCall(hello.session_id, "AcceptInbound")) {
    return {}; // the transport NACKs it
  }
  // On the owner, before the bundle's callbacks exist: bind the stream now. Media is read on the
  // transport's I/O, so the first frame must already see this call's stream (never the last one's).
  BindInboundPeer(hello.session_id, hello.peer_id);
  return MakeBundleCallbacks(hello.session_id, /*fixed_stream=*/0, "Inbound call-media", hello.peer_id);
}

void CallDirectPath::BindInboundPeer(const std::string& call_id, const std::string& inbound_peer_id) {
  // Prefer call-roster Account ID for the stream id (the session's, StreamIdOf). The hello's peer is the mesh
  // PeerId; hashing that yields a different stream_id than SoftMigrate (account:…). Never use
  // P2pPeerIdentityForCall as the mapping — with N≥2 remotes it returns an arbitrary peer
  // (dogfood: Moto PeerId → wrong person stream).
  std::string identity = inbound_peer_id;
  // Whether the hello's PeerId is known to be this account's (a contact's device, a learned mapping):
  // only then may it stand for the account's answer — a guessed identity just labels the stream.
  bool identity_known = inbound_peer_id.rfind("account:", 0) == 0;
  if (inbound_peer_id.rfind("account:", 0) != 0) {
    if (auto mapped = host_.RelayIdentityForMeshPeerId(call_id, inbound_peer_id);
        mapped && mapped->has_value() && !mapped->value().empty()) {
      identity = mapped->value();
      identity_known = true;
    } else if (!media_peer_identity_.empty() && media_peer_identity_.rfind("account:", 0) == 0) {
      // Last resort for 1:1 before contacts hydrate — only when dialed peer is the sole remote.
      if (auto sole = host_.PeerIdentityForCall(call_id);
          sole && sole->has_value() && sole->value() == media_peer_identity_) {
        identity = media_peer_identity_;
      }
    }
  }
  if (!identity.empty() && identity.rfind("account:", 0) == 0) {
    media_peer_identity_ = identity;
    receive_->remote_stream.store(session_.StreamIdOf(identity), std::memory_order_release);
    if (!inbound_peer_id.empty() && inbound_peer_id != identity) {
      log().info << "Inbound call-media mapped PeerId→account stream identity peer_id="
                 << pp::logging::LogId(inbound_peer_id) << " account=" << pp::logging::LogId(identity);
    }
    // V070 3: a hello is no accept (anyone holding the call id can dial); the first frame under the call's key is.
    if (!identity_known) {
      log().info << "Inbound call-media hello from an unmapped PeerId " << pp::logging::LogId(inbound_peer_id)
                 << " call_id=" << pp::logging::LogId(call_id);
    }
  } else {
    // Do not hash PeerId into a mixer track — SoftMigrate uses Account stream ids. Defer until
    // BeginSession / CallAccept teaches PeerId→Account (moto contact often lacks peer_id).
    receive_->remote_stream.store(0, std::memory_order_release);
    log().warning << "Inbound call-media stream identity not account: peer_id="
                  << pp::logging::LogId((inbound_peer_id.empty() ? "(empty)" : inbound_peer_id))
                  << " — deferring on_audio stream_id until Account identity known";
  }
  inbound_deferred_peer_id_ = (inbound_peer_id.rfind("account:", 0) == 0) ? std::string{} : inbound_peer_id;
}

LivePairCallbacks CallDirectPath::MakeBundleCallbacks(const std::string& call_id, const uint32_t fixed_stream,
                                                      const char* label, const std::string& inbound_peer_id) {
  LivePairCallbacks cbs;
  // V070 3: what arrives under the call's key on the leg, reported once (the first frame) or as it comes (a note).
  cbs.on_note = [outbox = outbox_, call_id, inbound_peer_id](const std::vector<uint8_t>& note) {
    outbox.Emit(direct_event::NoteIn{call_id, inbound_peer_id, note});
  };
  // Edges: the transport calls these on its I/O thread — they only report.
  cbs.on_connected = [outbox = outbox_, call_id, label]() {
    outbox.Emit(direct_event::BundleConnected{call_id, label});
  };
  // The pair leg's receive side, on the transport's I/O: an unbound stream comes back as the path's own rebind.
  cbs.on_media =
      [gate = receive_, engine = engine_, unbound = outbox_.For<LivePairStreamUnbound>([](LivePairStreamUnbound e) {
        return DirectPathEvent{direct_event::RebindInboundStream{std::move(e.session_id)}};
      }),
       wait_clock = &wait_clock_, call_id, fixed_stream,
       proven = inbound_peer_id.empty() ? nullptr : std::make_shared<std::atomic<bool>>(false), outbox = outbox_,
       inbound_peer_id](uint8_t channel, const LiveFrameInfo& info, const std::vector<uint8_t>& payload) {
        if (proven && !proven->exchange(true, std::memory_order_acq_rel)) {
          outbox.Emit(direct_event::KeyProven{call_id, inbound_peer_id}); // the leg opened a frame under the call's key
        }
        LivePairPath::Receive(*gate, *engine, unbound, *wait_clock, call_id, fixed_stream, channel, info, payload);
      };
  cbs.on_failed = [outbox = outbox_, call_id](const LiveTransportFailure& failure) {
    outbox.Emit(direct_event::BundleFailed{call_id, failure.message, failure.GetCode()});
  };
  // k4: the call lost its last path — reconnect window (the offerer re-anchors).
  cbs.on_path_lost = [outbox = outbox_, call_id]() { outbox.Emit(direct_event::PathLost{call_id}); };
  // K014: the peer ended the call (bye): no failure, no reconnect.
  cbs.on_remote_ended = [outbox = outbox_, call_id]() { outbox.Emit(direct_event::PeerEnded{call_id}); };
  // k3: the transport moved the call to another path; the path label (UI snapshot) follows.
  cbs.on_path_changed = [outbox = outbox_, call_id](LiveLinkKind kind) {
    outbox.Emit(direct_event::PathChanged{call_id, kind});
  };
  return cbs;
}

void CallDirectPath::OnBundleFailed(const std::string& call_id, const std::string& reason,
                                    const LiveTransportErr code) {
  if (YieldsToHop(call_id, reason, code == LiveTransportErr::StreamClosed, DirectMediaReady())) {
    return;
  }
  if (code == LiveTransportErr::Dropped) {
    SurfaceDropped(call_id, reason); // K014: the leg had connected — never a connect failure
    return;
  }
  log().warning << "Call-media failed call_id=" << pp::logging::LogId(call_id) << " reason=" << reason;
  SurfaceConnectFailed(call_id, reason, /*stop_media=*/true);
}

void CallDirectPath::OnPathLost(const std::string& call_id) {
  // The peer releasing its 1:1 stream for the hop (SoftMigrate) closes it as bare as a lost path
  // (K014): when the call moves onto the hop, nothing reconnects. The lost stream is not "up".
  if (YieldsToHop(call_id, "path lost", /*soft_close=*/false, /*direct_ready=*/false)) {
    return;
  }
  Step(LivePathEvent::LinkLost, call_id, media_peer_identity_);
}

void CallDirectPath::OnPeerEnded(const std::string& call_id) {
  if (!ForThisCall(call_id, "PeerEnded") || !PairPath().Runs()) {
    return;
  }
  // K014: the peer hung up. Its call_leave (control lane) ends the call; until then nothing here
  // judges the stream it closed — no reconnect, no connect failure, no "dropped".
  log().info << "call-media: the peer ended the call call_id=" << pp::logging::LogId(call_id);
  peer_ended_ = true;
  CancelReanchor();
  CancelDirectUpgrade();
  CancelRelayStandby();
  CancelEscalateReach();
  reports_.Emit(direct_report::PeerEnded{call_id, media_peer_identity_});
  reports_.Emit(direct_report::Changed{call_id_});
}

bool CallDirectPath::YieldsToHop(const std::string& call_id, const std::string& reason, const bool soft_close,
                                 const bool direct_ready) {
  CallMedia* call_media = engine_->Runs() ? CallMediaFor(call_id) : nullptr;
  BundleFailureInput in;
  in.engine_call = engine_->Runs();
  in.engine_running = engine_->Runs() || engine_->RunsAnother();
  in.direct_ready = direct_ready;
  // IsPacketMode() is also true for 1:1 capture — the hop must be attached.
  in.relay_attached = call_media && call_media->HopAttached();
  in.media_connected = direct_connected_at_ms_ > 0 || in.relay_attached;
  in.relay_pending = call_media && (call_media->HopInFlight() || call_media->ExpectsHop());
  in.soft_close = soft_close;
  switch (DecideBundleFailure(in)) {
    case BundleFailureAction::Ignore:
      return true;
    case BundleFailureAction::CarriedByRelay:
      log().info << "Ignoring call-media fail after SoftMigrate/SFU call_id=" << pp::logging::LogId(call_id)
                 << " reason=" << reason;
      direct_.Detach(call_id_);
      ClearMediaFailure();
      reports_.Emit(direct_report::Connected{call_id});
      reports_.Emit(direct_report::Changed{call_id_});
      return true;
    case BundleFailureAction::AwaitRelay:
      log().info << "Ignoring call-media fail while awaiting SFU attach call_id=" << pp::logging::LogId(call_id)
                 << " reason=" << reason;
      if (call_media) {
        call_media->ExpectHopAttach();
      }
      Step(LivePathEvent::Release, call_id_, media_peer_identity_); // the pair lets go: the relay has the call
      direct_.Detach(call_id_);
      ClearMediaFailure();
      reports_.Emit(direct_report::InboxSyncWanted{call_id_});
      // Nothing is live until the hop attaches: the call waits for it (not "connected").
      reports_.Emit(direct_report::HandedToHop{call_id});
      reports_.Emit(direct_report::Changed{call_id_});
      return true;
    case BundleFailureAction::Fail:
      break;
  }
  return false;
}

CallDirectPath::~CallDirectPath() {
  receive_->open.store(false, std::memory_order_release); // frames still in flight on I/O drop
  session_.ClosePairPath();                               // it rides what this path lent it (the transport, the reach)
}

void CallDirectPath::SetReachDeps(mesh::PeerReachPorts reach) {
  reach_.SetDeps(std::move(reach));
}

void CallDirectPath::SetConnectDiagProbe(LiveConnectEnvProbe probe) {
  pair_.SetDiagProbe(std::move(probe));
}

void CallDirectPath::SetSeedWarm(std::function<void()> warm) {
  seed_warm_ = std::move(warm);
}

void CallDirectPath::SetSeedReserve(std::function<void()> reserve) {
  seed_reserve_ = std::move(reserve);
}

void CallDirectPath::SetSeedParkAwait(mesh::PeerReachCoordinator::SeedParkAwait park) {
  // Remember the outcome so the UI can say why a connect failed (no seed reachable, e.g. a VPN
  // that drops UDP) — the reach coordinator itself keeps nothing across attempts.
  reach_.SetSeedParkAwait([state = seed_park_state_, wait_clock = &wait_clock_, park = std::move(park)](
                              std::function<void(bool)> done, int timeout_ms) {
    const int64_t started = wait_clock->NowMs();
    const uint64_t epoch = state->epoch.load(std::memory_order_acquire);
    park(
        [state, wait_clock, done = std::move(done), started, epoch, timeout_ms](bool parked) {
          const int64_t elapsed_ms = wait_clock->NowMs() - started;
          if (SeedParkOutcome::SeedUnreachable(parked, elapsed_ms, timeout_ms, epoch,
                                               state->epoch.load(std::memory_order_acquire))) {
            state->unreachable.store(true, std::memory_order_release);
          }
          done(parked);
        },
        timeout_ms);
  });
}

LiveLinkCounters CallDirectPath::MediaLinkCounters() const {
  return direct_.IsActive() ? direct_.ActiveLinkCounters() : LiveLinkCounters{};
}

std::string CallDirectPath::MediaPathKind() const {
  // The bound link is the truth: an answerer's inbound leg can ride a relay carrier while the
  // reach loop (and the dialer-only hop registry) think "punched" (dogfood 2026-09-24).
  if (direct_.IsActive() && direct_.ActiveLinkKind() == LiveLinkKind::Relayed) {
    return "circuit";
  }
  // A direct bound link wins over a relay hop still registered for the peer: after a k3
  // migration the relay stays the call's fallback, not its path.
  const bool bound_direct = direct_.IsActive() && direct_.ActiveLinkKind() == LiveLinkKind::Direct;
  if (bound_direct && reach_kind_ == mesh::PeerLinkKind::Relayed) {
    // Same rule the other way: the reach loop settled over the circuit while the call is bound on a
    // direct (punched) link the peer's hello opened — that call is not relayed (hard-lab FLIP race:
    // "circuit" skipped the relay standby and ran a pointless direct upgrade).
    return "punched";
  }
  if (!bound_direct && reach_.HasRelayHop(media_peer_identity_)) {
    return "circuit";
  }
  switch (reach_kind_) {
    case mesh::PeerLinkKind::Direct:
      return "direct";
    case mesh::PeerLinkKind::Punched:
      return "punched";
    case mesh::PeerLinkKind::Relayed:
      return "circuit";
    case mesh::PeerLinkKind::Unknown:
      break;
  }
  return {};
}

bool CallDirectPath::DirectMediaReady() const {
  return direct_.Phase() == LivePairSessionPhase::MediaReady;
}

void CallDirectPath::SetDirectArmingPorts(CallDirectArmingPorts ports) {
  arming_ = std::move(ports);
}

void CallDirectPath::SetDialWaitBudgetMsForTest(const int budget_ms) {
  reach_.SetDialBudgetMsForTest(budget_ms);
}

void CallDirectPath::SetConnectAttemptTimeoutMsForTest(const int timeout_ms) {
  pair_.SetAttemptTimeoutMsForTest(timeout_ms);
}

void CallDirectPath::SetSeatPorts(CallDirectSeatPorts ports) {
  seat_ = std::move(ports);
}

LiveSessionPath CallDirectPath::PairPath() const {
  const LiveSessionPath& path = session_.Path();
  if (path.On(LivePathKind::Pair) || path.Is(LiveSessionPath::State::Stopped)) {
    return path;
  }
  return LiveSessionPath{}; // the relay's (or nothing yet): nothing of the pair's runs
}

bool CallDirectPath::DirectArmed() const {
  return !arming_.IsBound() || (arming_.direct_ops_allowed && arming_.direct_ops_allowed());
}

LivePathFacts CallDirectPath::PathFacts(const std::string& call_id, const std::string& peer_identity) {
  LivePathFacts facts;
  facts.peer_known = !peer_identity.empty();
  facts.media_live = !call_id.empty() && engine_->Runs() && (DirectMediaReady() || MediaConnected(call_id));
  return facts;
}

void CallDirectPath::OnPathChanged(const LiveSessionPath& prev, const LivePathEvent event, const std::string& call_id) {
  const LiveSessionPath& now = PairPath();
  log().info << "path=" << LivePathStateName(prev.state) << "/" << LivePathWhyName(prev.why) << "->"
             << LivePathStateName(now.state) << "/" << LivePathWhyName(now.why) << " event=" << LivePathEventName(event)
             << " call_id=" << pp::logging::LogId(call_id)
             << " connect_gen=" << connect_generation_.load(std::memory_order_acquire);
  if (now.Is(LiveSessionPath::State::Connecting) || now.Is(LiveSessionPath::State::Live) ||
      now.Recovering(LiveSessionPath::Why::NeverHeard)) {
    ArmDirectHealthTimer();
  } else if (now.Is(LiveSessionPath::State::Idle) || now.Is(LiveSessionPath::State::Stopped)) {
    CancelDirectHealthTimer();
    if (prev.On(LivePathKind::Pair) && prev.Runs()) {
      session_.ResetLiveness(); // the pair stopped carrying: its peer's clock starts over
    }
  }
}

LivePathDecision CallDirectPath::Step(const LivePathEvent event, const std::string& call_id,
                                      const std::string& peer_identity) {
  const LivePathFacts facts = PathFacts(call_id, peer_identity);
  const LiveSessionPath prev = session_.Path();
  const LivePathStep step = session_.StepPath(event, facts);
  if (step.decision == LivePathDecision::Ignore) {
    log().info << "path ignore event=" << LivePathEventName(event) << " state=" << LivePathStateName(prev.state)
               << " call_id=" << pp::logging::LogId(call_id);
    return step.decision;
  }
  if (step.decision == LivePathDecision::Transition && !(step.next == prev)) {
    OnPathChanged(prev, event, call_id);
    reports_.Emit(direct_report::Progress{call_id_, session_.Path()}); // the call's Status is its projection
  } else {
    log().info << "path keep state=" << LivePathStateName(prev.state) << " event=" << LivePathEventName(event)
               << " call_id=" << pp::logging::LogId(call_id);
  }

  const bool moved = step.decision == LivePathDecision::Transition;
  switch (event) {
    case LivePathEvent::NeverHeard:
      if (PairPath().Recovering(LiveSessionPath::Why::NeverHeard)) {
        std::string peer = peer_identity.empty() ? media_peer_identity_ : peer_identity;
        const std::string cid = call_id.empty() ? call_id_ : call_id;
        if (peer.empty() && !cid.empty()) {
          if (auto resolved = host_.PeerIdentityForCall(cid); resolved && resolved->has_value()) {
            peer = **resolved;
          }
        }
        if (!cid.empty() && !peer.empty()) {
          EscalateTxOnlyViaCircuit(cid, peer);
        }
      }
      break;
    case LivePathEvent::Migrated:
      // A never-heard call that moved (k3-4), or a reconnected one (k4), carries again on its new link: chrome follows.
      if (moved) {
        CancelReanchor();
        reports_.Emit(direct_report::Connected{call_id});
      }
      break;
    case LivePathEvent::LinkLost:
      if (moved) {
        reports_.Emit(direct_report::Changed{call_id_});
        // The offerer reaches the peer again and moves the call onto that link; the answerer's
        // transport accepts the migrate (invite / accept is the agreement, as for the first connect).
        if (session_offerer_) {
          ScheduleReanchor(LivePairPath::ReanchorWhen::Now);
        }
      }
      break;
    case LivePathEvent::Connect:
    case LivePathEvent::Connected:
    case LivePathEvent::Failed:
    case LivePathEvent::Escalated:
    case LivePathEvent::Release:
    case LivePathEvent::Stop:
    case LivePathEvent::RelayWait: // the relay's events: not stepped here
    case LivePathEvent::RelayAttach:
    case LivePathEvent::RelayMove:
    case LivePathEvent::Seated:
    case LivePathEvent::SeatLost:
    case LivePathEvent::RelayGaveUp:
      break;
  }
  return step.decision;
}

void CallDirectPath::SetOutbox(OwnerOutbox<DirectPathEvent> outbox) {
  outbox_ = std::move(outbox);
  pair_.SetConnectOutbox(outbox_.For<ConnectEvent>(
      [](ConnectEvent event) { return DirectPathEvent{direct_event::ForConnect{std::move(event)}}; }));
  pair_.SetOutbox(outbox_.For<LivePairPathEvent>([](LivePairPathEvent event) { return DirectPathEvent{event}; }));
}

void CallDirectPath::SetLivePolicy(const ILivePolicy* policy) {
  live_policy_ = policy;
  pair_.SetPolicy(policy ? *policy : CallLivePolicy::Unbound());
}

void CallDirectPath::HandlePathEvent(const LivePairPathEvent& event) {
  std::visit(
      [this](const auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_pair_path_event::UpgradeDue>) {
          if (pair_.OnUpgradeDue()) {
            OnDirectUpgradeFire();
          }
        } else if constexpr (std::is_same_v<E, live_pair_path_event::StandbyDue>) {
          if (pair_.OnStandbyDue()) {
            OnRelayStandbyFire();
          }
        } else if constexpr (std::is_same_v<E, live_pair_path_event::ReanchorDue>) {
          if (pair_.OnReanchorDue()) {
            Reanchor(call_id_);
          }
        } else {
          static_assert(!sizeof(E), "handle every LivePairPathEvent");
        }
      },
      event);
}

void CallDirectPath::Handle(DirectPathEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, direct_event::HealthTick>) {
          if (direct_health_timer_id_ == 0) {
            return; // cancelled since
          }
          direct_health_timer_id_ = outbox_.After(std::chrono::milliseconds(1000), direct_event::HealthTick{});
          OnDirectHealthTimerFire();
        } else if constexpr (std::is_same_v<E, direct_event::ReserveRenewTick>) {
          if (reserve_renew_timer_id_ == 0) {
            return;
          }
          reserve_renew_timer_id_ =
              outbox_.After(std::chrono::milliseconds(reserve_renew_interval_ms_), direct_event::ReserveRenewTick{});
          OnReserveRenewFire();
        } else if constexpr (std::is_same_v<E, LivePairPathEvent>) {
          HandlePathEvent(e);
        } else if constexpr (std::is_same_v<E, direct_event::RecoveryGraceOver>) {
          if (Current(e.epoch)) {
            FailUnlessDirectRecovered(e.call_id, e.error, /*grace_used=*/true);
          }
        } else if constexpr (std::is_same_v<E, direct_event::BundleConnected>) {
          log().info << e.label << " connected call_id=" << pp::logging::LogId(e.call_id);
          CommitDirectConnected(e.call_id);
          SendAcceptOnLeg(e.call_id);
        } else if constexpr (std::is_same_v<E, direct_event::KeyProven>) {
          OnKeyProven(e.call_id, e.peer_id);
        } else if constexpr (std::is_same_v<E, direct_event::NoteIn>) {
          OnNoteIn(e.call_id, e.peer_id, e.note);
        } else if constexpr (std::is_same_v<E, direct_event::BundleFailed>) {
          OnBundleFailed(e.call_id, e.reason, e.code);
        } else if constexpr (std::is_same_v<E, direct_event::PathLost>) {
          OnPathLost(e.call_id);
        } else if constexpr (std::is_same_v<E, direct_event::PeerEnded>) {
          OnPeerEnded(e.call_id);
        } else if constexpr (std::is_same_v<E, direct_event::PathChanged>) {
          OnPathChanged(e.call_id, e.kind);
        } else if constexpr (std::is_same_v<E, direct_event::EscalateRestart>) {
          if (Current(e.epoch)) {
            RestartAfterEscalate(e.call_id, e.peer);
          }
        } else if constexpr (std::is_same_v<E, direct_event::StartOfferer>) {
          RunOffererStart(e.call_id, e.peer);
        } else if constexpr (std::is_same_v<E, direct_event::RebindInboundStream>) {
          RebindInboundStream(e.call_id);
        } else if constexpr (std::is_same_v<E, direct_event::ForConnect>) {
          pair_.Handle(e.event);
        } else if constexpr (std::is_same_v<E, direct_event::StepReady>) {
          if (Current(e.epoch)) {
            steps_.Run(e.step.id, e.step.value.get());
          } else {
            steps_.Drop(e.step.id); // issued under work the path has superseded since
          }
        } else {
          static_assert(!sizeof(E), "handle every DirectPathEvent");
        }
      },
      event);
}

void CallDirectPath::OnPathChanged(const std::string& call_id, const LiveLinkKind kind) {
  log().info << "call-media path migrated call_id=" << pp::logging::LogId(call_id)
             << " path=" << (kind == LiveLinkKind::Relayed ? "circuit" : "direct");
  // A live call moved onto a relayed link: a failover onto its relayed standby (K003 / K013) or a quiet rebind (K011).
  // (A reconnect's re-anchor and the TX-only escalation come from other phases.)
  const bool relayed_from_live = kind == LiveLinkKind::Relayed && PairPath().Is(LiveSessionPath::State::Live);
  if (kind == LiveLinkKind::Direct) {
    CancelDirectUpgrade();
    ArmRelayStandby(call_id); // after a failover onto a direct standby, keep a relay behind it
    // Off the relay onto a link the upgrade punch (or the peer's punch) opened.
    if (reach_kind_ == mesh::PeerLinkKind::Relayed || reach_kind_ == mesh::PeerLinkKind::Unknown) {
      reach_kind_ = mesh::PeerLinkKind::Punched;
    }
  } else {
    reach_kind_ = mesh::PeerLinkKind::Relayed;
  }
  Step(LivePathEvent::Migrated, call_id);
  if (relayed_from_live) {
    // A relayed call, Live: its upgrade punches start over, as on a network change (k3, K012).
    CancelDirectUpgrade();
    ArmDirectUpgrade(call_id);
  }
}

void CallDirectPath::CancelDirectHealthTimer() {
  outbox_.Cancel(direct_health_timer_id_);
}

void CallDirectPath::ArmDirectHealthTimer() {
  CancelDirectHealthTimer();
  // ~1s tick while Connecting/Live/Degraded — primary connect health / TX-only path (no UI poll).
  direct_health_timer_id_ = outbox_.After(std::chrono::milliseconds(1000), direct_event::HealthTick{});
}

void CallDirectPath::CancelReserveRenewal() {
  outbox_.Cancel(reserve_renew_timer_id_);
}

void CallDirectPath::ArmReserveRenewal() {
  CancelReserveRenewal();
  if (!seed_reserve_) {
    return;
  }
  // Reservations are a 15 s lease (StartReserve TTL) and nothing else renews them; a caller that
  // dials after the lease lapses finds no park (dogfood 2026-09-24 "Couldn't connect"). 10 s keeps
  // one lease overlapping the next, so the relay link also stays hot throughout.
  reserve_renew_timer_id_ =
      outbox_.After(std::chrono::milliseconds(reserve_renew_interval_ms_), direct_event::ReserveRenewTick{});
}

void CallDirectPath::OnReserveRenewFire() {
  if (!PairPath().Runs()) {
    CancelReserveRenewal();
    return;
  }
  log().info << "circuit reserve renew call_id=" << pp::logging::LogId(call_id_);
  if (seed_reserve_) {
    seed_reserve_();
  }
}

// --- k3: a relayed call keeps trying for a direct path; the transport moves onto it by itself ------

LivePairPath::Facts CallDirectPath::PathFacts(const std::string& call_id) {
  LivePairPath::Facts facts;
  facts.offerer = session_offerer_;
  facts.has_session = !call_id.empty();
  facts.same_session = call_id == call_id_;
  facts.on_relay = MediaPathKind() == "circuit";
  facts.has_circuit_reach = reach_.HasCircuitReach();
  return facts;
}

void CallDirectPath::ArmDirectUpgrade(const std::string& call_id) {
  const LivePairPath::Facts facts = PathFacts(call_id);
  if (!pair_.MayArmUpgrade(facts)) {
    if (facts.offerer && facts.has_session && facts.on_relay && !(pair_.UpgradeArmed() && facts.same_session)) {
      log().info << "direct upgrade: not for this pair (a mobile end anchors on the relay) call_id="
                 << pp::logging::LogId(call_id);
    }
    return;
  }
  CancelDirectUpgrade();
  pair_.StartUpgrade(); // the policy's first wait (k3: 3 s)
}

void CallDirectPath::ScheduleDirectUpgrade() {
  if (!pair_.ScheduleUpgrade()) {
    log().info << "direct upgrade: giving up call_id=" << pp::logging::LogId(call_id_) << " (stays on the relay)";
  }
}

void CallDirectPath::CancelDirectUpgrade() {
  pair_.CancelUpgradeTimer();
  pair_.DisarmUpgrade();
}

void CallDirectPath::OnDirectUpgradeFire() {
  const std::string call_id = pair_.UpgradeArmed() ? call_id_ : std::string{};
  if (call_id.empty() || !PairPath().Is(LiveSessionPath::State::Live) || MediaPathKind() != "circuit") {
    CancelDirectUpgrade();
    return;
  }
  const int attempt = pair_.BeginUpgradeAttempt();
  const std::string peer_id = CallPeerMeshId();
  log().info << "direct upgrade attempt=" << attempt << " call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_id);
  reach_.UpgradeToDirect(
      peer_id,
      OnOwner<mesh::PeerReachCoordinator::UpgradeRoe>([this, call_id](mesh::PeerReachCoordinator::UpgradeRoe result) {
        if (!pair_.UpgradeArmed()) {
          return;
        }
        if (result) {
          log().info << "direct upgrade: direct link up call_id=" << pp::logging::LogId(call_id)
                     << " (the call moves onto it)";
          return; // PathMigrated cancels the schedule; a failed migration retries from the transport
        }
        log().info << "direct upgrade miss call_id=" << pp::logging::LogId(call_id)
                   << " err=" << result.error().message;
        ScheduleDirectUpgrade();
      }));
}

// --- k6: a direct call keeps a relayed standby (K003) -----------------------------------------------

void CallDirectPath::ArmRelayStandby(const std::string& call_id) {
  if (!pair_.MayArmStandby(PathFacts(call_id))) {
    return;
  }
  CancelRelayStandby();
  pair_.StartStandby(); // the policy's first wait (K003: 5 s)
}

void CallDirectPath::ScheduleRelayStandby() {
  if (!pair_.ScheduleStandby()) {
    log().info << "relay standby: giving up call_id=" << pp::logging::LogId(call_id_) << " (a lost path re-anchors)";
  }
}

void CallDirectPath::CancelRelayStandby() {
  pair_.CancelStandbyTimer();
  if (standby_reach_id_ != 0) {
    reach_.Cancel(standby_reach_id_);
    standby_reach_id_ = 0;
  }
  pair_.DisarmStandby();
}

void CallDirectPath::OnRelayStandbyFire() {
  const std::string call_id = pair_.StandbyArmed() ? call_id_ : std::string{};
  const bool still_wanted = !call_id.empty() && PairPath().Is(LiveSessionPath::State::Live) &&
                            MediaPathKind() != "circuit" && PathPolicyFor(call_id).want_relay_standby;
  if (!still_wanted) {
    CancelRelayStandby();
    return;
  }
  if (direct_.StandbyLinkKind() == LiveLinkKind::Relayed) {
    // The relayed path the call left for a direct one stayed as its standby: nothing to build.
    log().info << "relay standby up call_id=" << pp::logging::LogId(call_id) << " (kept from the relayed path)";
    CancelRelayStandby();
    return;
  }
  const int attempt = pair_.BeginStandbyAttempt();
  const std::string peer_id = CallPeerMeshId();
  mesh::PeerReachRequest request;
  request.keys.push_back(peer_id);
  request.mode = mesh::PeerReachMode::Reach;
  request.exclude_direct = true; // a circuit, beside the direct link the call is on
  const LiveStandbyPriority priority = StandbyPriorityFor(PathPolicyFor(call_id), MediaPathKind() == "punched");
  request.circuit_standby_priority = priority == LiveStandbyPriority::High     ? mesh::CircuitStandbyPriority::High
                                     : priority == LiveStandbyPriority::Medium ? mesh::CircuitStandbyPriority::Medium
                                                                               : mesh::CircuitStandbyPriority::Low;
  log().info << "relay standby attempt=" << attempt << " call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_id) << " priority=" << LiveStandbyPriorityName(priority);
  const auto retry = [this, call_id]() {
    if (pair_.StandbyArmed() && call_id == call_id_) {
      ScheduleRelayStandby();
    }
  };
  standby_reach_id_ = reach_.Ensure(
      std::move(request), OnOwner<mesh::PeerReachCoordinator::ReachRoe>(
                              [this, call_id, retry](mesh::PeerReachCoordinator::ReachRoe reached) {
                                if (!(pair_.StandbyArmed() && call_id == call_id_)) {
                                  return;
                                }
                                standby_reach_id_ = 0;
                                if (!reached) {
                                  log().info << "relay standby: no circuit (" << reached.error().message << ")";
                                  retry();
                                  return;
                                }
                                direct_.AddStandby(
                                    LiveLinkKind::Relayed, OnOwner<Roe<void>>([this, call_id, retry](Roe<void> added) {
                                      if (!(pair_.StandbyArmed() && call_id == call_id_)) {
                                        return;
                                      }
                                      if (!added) {
                                        log().info << "relay standby: not added (" << added.error().message << ")";
                                        retry();
                                        return;
                                      }
                                      log().info << "relay standby up call_id=" << pp::logging::LogId(call_id);
                                      pair_.DisarmStandby();
                                    }));
                              }));
}

void CallDirectPath::ApplyPathPolicyToTransport(const std::string& call_id) {
  direct_.SetAutoMigrateToDirect(PathPolicyFor(call_id).upgrade_to_direct);
}

// --- k6: the pair's path policy changed (a mobility class flipped mid-call) ----------------------

void CallDirectPath::OnPathPolicyChanged(const std::string& call_id) {
  if (call_id != call_id_ || !PairPath().Runs()) {
    return;
  }
  const LivePathPolicy policy = PathPolicyFor(call_id);
  log().info << "path policy call_id=" << pp::logging::LogId(call_id)
             << " upgrade=" << (policy.upgrade_to_direct ? 1 : 0) << " relay=" << LiveRelayRoleName(policy.relay_role)
             << " relay_only=" << (policy.relay_only ? 1 : 0)
             << " race_circuit=" << (policy.race_circuit_at_start ? 1 : 0);
  ApplyPathPolicyToTransport(call_id);
  if (!policy.upgrade_to_direct) {
    CancelDirectUpgrade();
  } else if (PairPath().Is(LiveSessionPath::State::Live)) {
    ArmDirectUpgrade(call_id);
  }
  if (PairPath().Is(LiveSessionPath::State::Live)) {
    ArmRelayStandby(call_id);
  }
}

// --- k5: the device's network changed -----------------------------------------------------------

void CallDirectPath::OnLocalNetworkChanged() {
  if (!PairPath().Runs()) {
    return;
  }
  const std::string& call_id = call_id_;
  switch (DecideOnNetworkChange(PairPath(), MediaPathKind() == "circuit", session_offerer_)) {
    case NetworkChangeAction::Reanchor:
      log().info << "network changed: re-anchoring after the links settle call_id=" << pp::logging::LogId(call_id);
      ScheduleReanchor(LivePairPath::ReanchorWhen::AfterNetworkMove); // K012: once the links settle
      return;
    case NetworkChangeAction::RestartDirectUpgrade:
      log().info << "network changed: direct upgrade starts over call_id=" << pp::logging::LogId(call_id);
      CancelDirectUpgrade();
      ArmDirectUpgrade(call_id);
      return;
    case NetworkChangeAction::None:
      return;
  }
}

// --- k4: re-anchor a call that lost its last path ----------------------------------------------

void CallDirectPath::ScheduleReanchor(const LivePairPath::ReanchorWhen when) {
  CancelReanchor();
  pair_.ScheduleReanchor(when);
}

void CallDirectPath::CancelReanchor() {
  pair_.CancelReanchorTimer();
  if (reanchor_reach_id_ != 0) {
    reach_.Cancel(reanchor_reach_id_);
    reanchor_reach_id_ = 0;
  }
  pair_.DisarmReanchor();
}

void CallDirectPath::Reanchor(const std::string& call_id) {
  if (!engine_->Runs() || !PairPath().Recovering(LiveSessionPath::Why::LinkLost)) {
    return;
  }
  const std::string peer_id = CallPeerMeshId();
  mesh::PeerReachRequest request;
  request.keys.push_back(peer_id);
  request.mode = mesh::PeerReachMode::Reach;
  // The same pair policy and H013 relays as the first connect (a relay-only pair stays relay-only).
  ApplyReachPolicy(request, call_id);
  log().info << "reconnect: reaching the peer again call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_id) << " advertised_relays=" << request.advertised_relays.size()
             << " exclude_direct=" << (request.exclude_direct ? 1 : 0)
             << " race_circuit=" << (request.race_circuit ? 1 : 0);
  const auto retry = [this, call_id]() {
    if (PairPath().Recovering(LiveSessionPath::Why::LinkLost) && pair_.ReanchorArmed() && call_id == call_id_) {
      ScheduleReanchor(LivePairPath::ReanchorWhen::AfterMiss); // K014: every 2 s for the window
    }
  };
  reanchor_reach_id_ = reach_.Ensure(
      std::move(request),
      OnOwner<mesh::PeerReachCoordinator::ReachRoe>([this, call_id,
                                                     retry](mesh::PeerReachCoordinator::ReachRoe reached) {
        if (!(pair_.ReanchorArmed() && call_id == call_id_)) {
          return;
        }
        reanchor_reach_id_ = 0;
        if (!PairPath().Recovering(LiveSessionPath::Why::LinkLost)) {
          return;
        }
        if (!reached) {
          log().info << "reconnect: peer not reached yet (" << reached.error().message << ")";
          retry();
          return;
        }
        const LiveLinkKind kind =
            reached->kind == mesh::PeerLinkKind::Relayed ? LiveLinkKind::Relayed : LiveLinkKind::Direct;
        direct_.MigrateTo(kind, OnOwner<Roe<void>>([this, call_id, retry](Roe<void> moved) {
                            if (!(pair_.ReanchorArmed() && call_id == call_id_)) {
                              return;
                            }
                            if (!moved && moved.error().code == static_cast<int32_t>(LiveTransportErr::AlreadyOnLink)) {
                              // The stream already rides the link the peer was reached on: the reconnect
                              // is done (a lab group call stayed Reconnecting on it and refused its hop).
                              log().info << "reconnect: the call is on the reached link call_id="
                                         << pp::logging::LogId(call_id);
                              Step(LivePathEvent::Migrated, call_id);
                              return;
                            }
                            if (!moved) {
                              log().info << "reconnect: migrate failed (" << moved.error().message << ")";
                              retry();
                            }
                            // OK: on_path_changed → PathMigrated → Live.
                          }));
      }));
}

void CallDirectPath::CancelEscalateReach() {
  if (escalate_reach_id_ != 0) {
    reach_.Cancel(escalate_reach_id_);
    escalate_reach_id_ = 0;
  }
}

void CallDirectPath::DialCallerAtAccept(const std::string& call_id, const std::string& peer_identity) {
  CancelAnswererDial();
  const std::string peer_id = ReachPeerIdFor(peer_identity);
  if (peer_id.empty() || peer_id.rfind("account:", 0) == 0) {
    log().info << "callee dial: no PeerId for the caller yet — waiting for its dial call_id="
               << pp::logging::LogId(call_id);
    return;
  }
  mesh::PeerReachRequest request;
  request.keys.push_back(peer_id);
  if (peer_id != peer_identity) {
    request.keys.push_back(peer_identity);
  }
  request.mode = mesh::PeerReachMode::Reach;
  ApplyReachPolicy(request, call_id);
  log().info << "callee dial: reaching the caller beside the wait call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_id) << " relays=" << request.advertised_relays.size()
             << " relay_only=" << (request.exclude_direct ? 1 : 0);
  answerer_dial_reach_id_ = reach_.Ensure(
      std::move(request),
      OnOwner<mesh::PeerReachCoordinator::ReachRoe>([this, call_id](mesh::PeerReachCoordinator::ReachRoe reached) {
        answerer_dial_reach_id_ = 0;
        if (reached) {
          log().info << "callee dial reached the caller call_id=" << pp::logging::LogId(call_id);
          return; // the wait settles on this link
        }
        log().info << "callee dial did not reach the caller (" << reached.error().message
                   << ") — waiting for its dial call_id=" << pp::logging::LogId(call_id);
      }));
}

void CallDirectPath::CancelAnswererDial() {
  if (answerer_dial_reach_id_ != 0) {
    reach_.Cancel(std::exchange(answerer_dial_reach_id_, 0));
  }
}

void CallDirectPath::OnDirectHealthTimerFire() {
  if (PairPath().Is(LiveSessionPath::State::Idle) || PairPath().Is(LiveSessionPath::State::Stopped)) {
    CancelDirectHealthTimer();
    return;
  }
  PollMeshConnectHealth();
  StepPeerLiveness();
}

void CallDirectPath::StepPeerLiveness() {
  // LS009 change 6: the 1:1 peer's V067 clock, on the frames the pair hands the engine; paused unless the pair is live.
  const LiveSessionPath pair = PairPath();
  if (!pair.Runs()) {
    return;
  }
  std::string peer = media_peer_identity_;
  if (peer.rfind("account:", 0) != 0) {
    auto resolved = host_.PeerIdentityForCall(call_id_);
    if (!resolved || !resolved->has_value()) {
      return;
    }
    peer = **resolved;
  }
  LiveLivenessInput in;
  in.now_ms = wait_clock_.NowMs();
  in.only = peer;
  in.our_media_live = pair.Is(LiveSessionPath::State::Live);
  in.frame_ms = [gate = receive_](const uint32_t stream) {
    return stream != 0 && stream == gate->remote_stream.load(std::memory_order_acquire)
               ? gate->last_frame_ms.load(std::memory_order_acquire)
               : 0;
  };
  session_.StepPairLiveness(in);
}

void CallDirectPath::OnPeerQuietChanged() {
  reports_.Emit(direct_report::Changed{call_id_});
}

void CallDirectPath::CommitDirectConnected(const std::string& call_id) {
  if (call_id.empty()) {
    return;
  }
  Step(LivePathEvent::Connected, call_id, media_peer_identity_);
  if (!PairPath().Is(LiveSessionPath::State::Live) && !PairPath().Recovering(LiveSessionPath::Why::NeverHeard)) {
    // Connected after this side's connect failed: a 1:1 call has ended on it (LS009 change 1), a group's leg waits
    // for its relay. Nothing resumes over it.
    log().info << "call-media connected after the path stopped call_id=" << pp::logging::LogId(call_id) << " — ignored";
    return;
  }
  ClearMediaFailure();
  if (direct_connected_at_ms_ <= 0) {
    direct_connected_at_ms_ = clock_.NowMs();
  }
  reports_.Emit(direct_report::Connected{call_id});
  ApplyPathPolicyToTransport(call_id);
  ArmDirectUpgrade(call_id);
  ArmRelayStandby(call_id);
  reports_.Emit(direct_report::Changed{call_id_});
}

std::optional<std::string> CallDirectPath::ArrivalIdentity(const std::string& call_id, const std::string& peer_id) {
  if (peer_id.empty() || host_.OwnAccountDevice(call_id, peer_id)) {
    log().info << "a leg from our own account's device is no accept call_id=" << pp::logging::LogId(call_id)
               << " peer=" << pp::logging::LogId(peer_id);
    return std::nullopt;
  }
  if (peer_id.rfind("account:", 0) == 0) {
    return peer_id;
  }
  if (auto mapped = host_.RelayIdentityForMeshPeerId(call_id, peer_id);
      mapped && mapped->has_value() && !mapped->value().empty()) {
    return mapped->value();
  }
  // Not learned yet (a first call): the key is the proof, and the call's one remote is who holds it (V070 3) — only
  // when our own account's devices are known; else it could be one of them, and the CallAccept decides (H013).
  if (!host_.KnowsOwnAccountDevices()) {
    log().info << "an unmapped leg is no accept without our device list call_id=" << pp::logging::LogId(call_id)
               << " peer=" << pp::logging::LogId(peer_id);
    return std::nullopt;
  }
  if (auto sole = host_.PeerIdentityForCall(call_id); sole && sole->has_value() && !sole->value().empty()) {
    return sole->value();
  }
  return std::nullopt;
}

void CallDirectPath::OnKeyProven(const std::string& call_id, const std::string& peer_id) {
  if (call_id != call_id_) {
    return;
  }
  if (auto identity = ArrivalIdentity(call_id, peer_id)) {
    log().info << "arrival: a frame opened under the call's key call_id=" << pp::logging::LogId(call_id)
               << " from=" << pp::logging::LogId(*identity) << " peer=" << pp::logging::LogId(peer_id);
    reports_.Emit(direct_report::Arrived{call_id, *identity, peer_id});
  }
}

void CallDirectPath::OnNoteIn(const std::string& call_id, const std::string& peer_id,
                              const std::vector<uint8_t>& note) {
  if (call_id != call_id_) {
    return;
  }
  auto detail = CallControlCodec::DecodeLegAccept(note);
  if (!detail) {
    return; // a note of another kind (none yet)
  }
  // An outbound leg is ours to the peer we dialed: its PeerId is the link's.
  const std::string from = peer_id.empty() ? direct_.ActiveRemotePeerId() : peer_id;
  if (auto identity = ArrivalIdentity(call_id, from)) {
    log().info << "accept on the leg call_id=" << pp::logging::LogId(call_id)
               << " from=" << pp::logging::LogId(*identity);
    reports_.Emit(direct_report::AcceptOnLeg{call_id, *identity, from, std::move(*detail)});
  }
}

void CallDirectPath::SendAcceptOnLeg(const std::string& call_id) {
  if (session_offerer_ || accept_on_leg_sent_ || call_id != call_id_) {
    return; // the callee's, once per session
  }
  auto detail = host_.AcceptSentForCall(call_id);
  if (!detail) {
    return;
  }
  accept_on_leg_sent_ = true;
  if (auto sent = direct_.SendNote(call_id, CallControlCodec::EncodeLegAccept(*detail)); !sent) {
    log().info << "accept on the leg not sent (" << sent.error().message << ") call_id=" << pp::logging::LogId(call_id);
    return; // it comes by message too
  }
  log().info << "accept sent on the leg call_id=" << pp::logging::LogId(call_id);
}

void CallDirectPath::RebindInboundStream(const std::string& call_id) {
  if (receive_->remote_stream.load(std::memory_order_acquire) != 0 || !engine_->Runs()) {
    return;
  }
  std::string account = media_peer_identity_;
  const std::string deferred = inbound_deferred_peer_id_;
  if (account.rfind("account:", 0) != 0 && !deferred.empty()) {
    if (auto mapped = host_.RelayIdentityForMeshPeerId(call_id, deferred);
        mapped && mapped->has_value() && !mapped->value().empty()) {
      account = mapped->value();
      media_peer_identity_ = account;
    }
  }
  if (account.rfind("account:", 0) != 0) {
    log().debug << "Inbound call-media stream still unknown peer_id=" << (deferred.empty() ? "(empty)" : deferred)
                << " media_peer="
                << pp::logging::LogId((media_peer_identity_.empty() ? "(empty)" : media_peer_identity_))
                << " call_id=" << pp::logging::LogId(call_id);
    return; // I/O asks again after its backoff
  }
  const uint32_t stream = session_.StreamIdOf(account);
  receive_->remote_stream.store(stream, std::memory_order_release);
  log().info << "Inbound call-media rebound stream_id=" << stream << " account=" << pp::logging::LogId(account)
             << " call_id=" << pp::logging::LogId(call_id);
}

bool CallDirectPath::MeshConnectMissingMic() const {
  return mesh_connect_missing_mic_;
}

bool CallDirectPath::MeshConnectSeedUnreachable() const {
  return seed_park_state_->unreachable.load(std::memory_order_acquire);
}

void CallDirectPath::ClearMediaFailure() {
  media_failure_ = MediaFailure::None;
  mesh_connect_missing_mic_ = false;
  seed_park_state_->unreachable.store(false, std::memory_order_release);
  seed_park_state_->epoch.fetch_add(1, std::memory_order_acq_rel);
}

void CallDirectPath::PollMeshConnectHealth() {
  const std::string& call_id = call_id_;
  PairHealthInput in;
  in.already_failed = media_failure_ != MediaFailure::None;
  in.engine_running = engine_->Runs();
  if (in.engine_running && !in.already_failed) {
    CallMedia* call_media = CallMediaFor(call_id);
    in.relay_in_flight = call_media && call_media->HopInFlight();
    in.relay_expected = call_media && call_media->ExpectsHop();
    in.connect_in_flight = pair_.InFlight();
    in.media_connected = MediaConnected(call_id);
    in.direct_ready = DirectMediaReady();
    in.direct_was_connected = direct_connected_at_ms_ > 0;
    in.relay_attached = HopAttachedFor(call_id);
    in.peer_ended = peer_ended_;
    in.has_call = !call_id.empty();
    if (in.has_call && !in.direct_ready) {
      if (auto joined = sessions_.CountJoined(call_id)) {
        in.n_joined = *joined;
      }
    }
    in.started_at_ms = engine_->StartedAtMs();
    in.now_ms = clock_.NowMs();
    in.timeout_ms = kMeshConnectTimeoutMs;
    if (in.direct_was_connected && !in.direct_ready) {
      if (stream_gone_since_ms_ == 0) {
        stream_gone_since_ms_ = in.now_ms;
      }
      in.stream_gone_ms = in.now_ms - stream_gone_since_ms_;
    } else {
      stream_gone_since_ms_ = 0;
    }
  }
  switch (DecidePairHealth(in)) {
    case PairHealthAction::None:
      return;
    case PairHealthAction::Healthy:
      ClearMediaFailure();
      MaybeEscalateTxOnlyDirect();
      return;
    case PairHealthAction::HealConnected:
      ClearMediaFailure();
      log().info << "Heal call-media connected from direct stream call_id=" << pp::logging::LogId(call_id);
      CommitDirectConnected(call_id);
      MaybeEscalateTxOnlyDirect();
      return;
    case PairHealthAction::Dropped:
      // K014: the leg's own report should have come; the call was connected, so it dropped.
      SurfaceDropped(call_id, "health: the 1:1 stream is gone after connect, no report");
      return;
    case PairHealthAction::TimedOut:
      break;
  }
  log().warning << "Mesh connect timeout call_id=" << pp::logging::LogId(call_id);
  mesh_connect_missing_mic_ = !engine_->HasLocalCapture();
  SurfaceConnectFailed(call_id, "mesh connect timeout", /*stop_media=*/true, CallMediaErrorKind::ConnectTimeout);
}

void CallDirectPath::MaybeEscalateTxOnlyDirect() {
  std::string peer = media_peer_identity_;
  const std::string& call_id = call_id_;
  if (peer.empty() && !call_id.empty()) {
    if (auto resolved = host_.PeerIdentityForCall(call_id); resolved && resolved->has_value()) {
      peer = **resolved;
    }
  }
  const auto snap = engine_->HealthSnapshot();
  LiveTxOnlyEscalationInput in;
  in.already_done = pair_.TxOnlyEscalated();
  in.relay_attached = HopAttachedFor(call_id_);
  in.stopping = PairPath().Is(LiveSessionPath::State::Stopped);
  // Bound-link truth: never "escalate via circuit" when media already rides a relay carrier.
  in.media_path_kind = MediaPathKind();
  in.has_circuit_reach = reach_.HasCircuitReach();
  in.direct_active = direct_.IsActive();
  in.active_session_id = call_id;
  in.media_session_id = PairPath().Runs() ? call_id_ : std::string{};
  in.rx_audio_frames = snap.rx_audio_frames;
  in.tx_audio_frames = snap.tx_audio_frames;
  in.direct_connected_at_ms = direct_connected_at_ms_;
  in.now_ms = clock_.NowMs();
  in.peer_nonempty = !peer.empty();
  if (!ShouldEscalateTxOnlyPair(in)) {
    return;
  }
  pair_.NoteTxOnlyEscalated();
  log().warning << "Call-media TX-only on path=" << (in.media_path_kind.empty() ? "unknown" : in.media_path_kind)
                << " — escalate via circuit call_id=" << pp::logging::LogId(call_id)
                << " peer=" << pp::logging::LogId(peer) << " tx_frames=" << snap.tx_audio_frames;
  Step(LivePathEvent::NeverHeard, call_id, peer);
}

void CallDirectPath::EscalateTxOnlyViaCircuit(const std::string& call_id, const std::string& peer) {
  // k3-4 make-before-break: the call keeps running on its path while a circuit to the peer is
  // built, then moves onto it. Only if that fails does the old break-before-make restart run.
  const std::string peer_id = CallPeerMeshId();
  if (peer_id.empty() || !reach_.HasCircuitReach()) {
    EscalateBreakBeforeMake(call_id, peer);
    return;
  }
  mesh::PeerReachRequest request;
  request.keys.push_back(peer_id);
  request.mode = session_offerer_ ? mesh::PeerReachMode::Reach : mesh::PeerReachMode::Await;
  request.exclude_direct = true;
  log().info << "TX-only escalate: building a circuit under the live call call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_id);
  escalate_reach_id_ = reach_.Ensure(
      std::move(request), OnOwner<mesh::PeerReachCoordinator::ReachRoe>(
                              [this, call_id, peer](mesh::PeerReachCoordinator::ReachRoe reached) {
                                escalate_reach_id_ = 0;
                                if (!engine_->Runs() || !PairPath().Recovering(LiveSessionPath::Why::NeverHeard)) {
                                  return;
                                }
                                if (!reached) {
                                  log().warning << "TX-only escalate: circuit failed (" << reached.error().message
                                                << ") — restarting via circuit";
                                  EscalateBreakBeforeMake(call_id, peer);
                                  return;
                                }
                                direct_.MigrateTo(
                                    LiveLinkKind::Relayed, OnOwner<Roe<void>>([this, call_id, peer](Roe<void> moved) {
                                      if (!engine_->Runs()) {
                                        return;
                                      }
                                      if (moved) {
                                        log().info << "TX-only escalate: call moved onto the circuit call_id="
                                                   << pp::logging::LogId(call_id);
                                        return; // on_path_changed → PathMigrated brings the planner back to Live
                                      }
                                      if (PairPath().Recovering(LiveSessionPath::Why::NeverHeard)) {
                                        log().warning << "TX-only escalate: migration failed (" << moved.error().message
                                                      << ") — restarting via circuit";
                                        EscalateBreakBeforeMake(call_id, peer);
                                      }
                                    }));
                              }));
}

void CallDirectPath::EscalateBreakBeforeMake(const std::string& call_id, const std::string& peer) {
  if (Step(LivePathEvent::Escalated, call_id, peer) == LivePathDecision::Ignore) {
    log().info << "TX-only escalate: not restarting (the relay's move takes the call) call_id="
               << pp::logging::LogId(call_id);
    return;
  }
  reach_kind_ = mesh::PeerLinkKind::Unknown;
  direct_connected_at_ms_ = 0;
  reach_.ForgetPath(peer);
  // Re-open transport under circuit without full engine Stop (keep capture).
  AbortConnectSequence();
  force_circuit_ensure_ = true; // consumed by the next reach (BuildReachRequest)
  direct_.Detach(call_id_);
  outbox_.Emit(direct_event::EscalateRestart{call_id, peer, session_.PathEpoch()});
}

void CallDirectPath::RestartAfterEscalate(const std::string& call_id, const std::string& peer) {
  if (!engine_->Runs()) {
    return;
  }
  log().info << "TX-only escalate BeginSession role=" << (session_offerer_ ? "offerer" : "answerer")
             << " call_id=" << pp::logging::LogId(call_id);
  if (auto started = BeginSession(call_id, peer, session_offerer_); !started) {
    log().warning << "TX-only escalate BeginSession failed: " << started.error().message;
    FailUnlessDirectRecovered(call_id, started.error().message);
  }
}

void CallDirectPath::AbortConnectSequence() {
  connect_generation_.fetch_add(1, std::memory_order_acq_rel);
  session_.AbortPair();
}

void CallDirectPath::FailUnlessDirectRecovered(const std::string& call_id, const std::string& err,
                                               const bool grace_used) {
  const LivePairSessionPhase phase = direct_.Phase();
  LiveConnectFailureFacts facts;
  facts.direct_media_ready = DirectMediaReady();
  facts.inbound_in_progress = phase == LivePairSessionPhase::HelloInbound || phase == LivePairSessionPhase::Adopting;
  facts.hello_grace_used = grace_used;
  switch (DecideConnectFailure(facts)) {
    case LiveConnectFailureDecision::Commit:
      log().info << "connect attempt failed but direct media is up (peer redial) — keep call_id="
                 << pp::logging::LogId(call_id) << " err=" << err;
      CommitDirectConnected(call_id);
      return;
    case LiveConnectFailureDecision::WaitForHello:
      log().info << "connect attempt failed while the peer's hello is in progress — grace call_id="
                 << pp::logging::LogId(call_id);
      (void)outbox_.After(kInboundRecoveryGrace, direct_event::RecoveryGraceOver{call_id, err, session_.PathEpoch()});
      return;
    case LiveConnectFailureDecision::Fail:
      break;
  }
  SurfaceConnectFailed(call_id, err, /*stop_media=*/true);
}

void CallDirectPath::SurfaceConnectFailed(const std::string& call_id, const std::string& err, const bool stop_media,
                                          const CallMediaErrorKind kind) {
  if (!err.empty()) {
    reports_.Emit(direct_report::MediaError{call_id_, err, kind});
  }
  // The end record's hints, read before StopMeshMedia resets them: this failure is what they explain (dogfood
  // 2026-10-01: the "turn off your VPN" hint never showed because the stop ran first).
  LiveCallFailure failure;
  failure.kind = kind;
  failure.missing_mic = MeshConnectMissingMic();
  failure.seed_unreachable = MeshConnectSeedUnreachable();
  StopFailedMedia(call_id, stop_media);
  if (!call_id.empty()) {
    reports_.Emit(direct_report::MediaAttempted{call_id});
  }
  Step(LivePathEvent::Failed, call_id, media_peer_identity_);
  media_failure_ = MediaFailure::ConnectFailed;
  // A 1:1 call ends on it with this record (the peer hears our leave); a group's leg waits for its relay.
  reports_.Emit(direct_report::MediaFailed{call_id, failure});
  reports_.Emit(direct_report::Changed{call_id_});
}

void CallDirectPath::SurfaceDropped(const std::string& call_id, const std::string& reason) {
  log().warning << "call-media dropped after connect call_id=" << pp::logging::LogId(call_id) << " reason=" << reason;
  reports_.Emit(direct_report::MediaError{call_id_, reason, CallMediaErrorKind::Dropped});
  StopFailedMedia(call_id, /*stop_media=*/true);
  Step(LivePathEvent::Failed, call_id, media_peer_identity_);
  media_failure_ = MediaFailure::Dropped;
  reports_.Emit(direct_report::MediaFailed{call_id, LiveCallFailure{CallMediaErrorKind::Dropped}});
  reports_.Emit(direct_report::Changed{call_id_});
}

void CallDirectPath::StopFailedMedia(const std::string& call_id, const bool stop_media) {
  // Stop late EnsureViaCircuit / StartBridge before chrome refresh (dogfood SIGSEGV after give-up).
  reach_.AbortCircuitAttempts();
  if (stop_media && engine_->Runs()) {
    StopMeshMedia(call_id); // it clears the failure: the caller records it after
  } else if (!media_peer_identity_.empty()) {
    reach_.AbandonDial(media_peer_identity_);
  }
}

void CallDirectPath::OnPeerGaveUpReaching(const std::string& call_id) {
  if (call_id != call_id_ || !PairPath().Runs() || session_offerer_ || media_failure_ != MediaFailure::None ||
      !pair_.InFlight()) {
    log().info << "peer gave up reaching us; not waiting for it call_id=" << pp::logging::LogId(call_id);
    return;
  }
  log().info << "peer gave up reaching us; stop waiting call_id=" << pp::logging::LogId(call_id);
  SurfaceConnectFailed(call_id, {}, /*stop_media=*/true);
}

std::string CallDirectPath::CallPeerMeshId() {
  // The peer's authenticated PeerId on the call's link — not ActiveParams().peer_key, which after a
  // path move is that link's dial key and can be a local alias (amp:burst:…): a relay cannot route
  // to it (hard-lab flip: the relay standby never came up).
  if (std::string peer_id = direct_.ActiveRemotePeerId(); !peer_id.empty()) {
    return peer_id;
  }
  if (std::string peer_id = ReachPeerIdFor(media_peer_identity_); !peer_id.empty()) {
    return peer_id;
  }
  return ReachPeerIdFor(direct_.ActiveParams().peer_key);
}

std::string CallDirectPath::ReachPeerIdFor(const std::string& key) {
  // Circuit / punch / OpenChannel keys are Amp PeerIds. Invite/Accept may pass account: —
  // resolve here (call roster knowledge).
  if (key.rfind("account:", 0) == 0) {
    if (auto mapped = host_.MeshPeerIdForAccount(key); mapped && mapped->has_value() && !mapped->value().empty()) {
      log().info << "CallMedia reach account→PeerId account=" << pp::logging::LogId(key)
                 << " peer_id=" << mapped->value();
      return mapped->value();
    }
  }
  return key;
}

mesh::PeerReachRequest CallDirectPath::BuildReachRequest(const LivePairConnectParams& params) {
  mesh::PeerReachRequest request;
  // Keep the account as an alias the mesh may know too (hard-lab / dogfood NAT: "endpoint not
  // registered").
  const std::string reach_key = ReachPeerIdFor(params.peer_key);
  request.keys.push_back(reach_key);
  if (reach_key != params.peer_key) {
    request.keys.push_back(params.peer_key);
  }
  // The offerer reaches; the answerer awaits the offerer's link (invite/accept is the agreement).
  request.mode = params.offerer ? mesh::PeerReachMode::Reach : mesh::PeerReachMode::Await;
  ApplyReachPolicy(request, params.session_id);
  // TX-only escalation: this connect insists on a relayed link (once).
  request.exclude_direct = std::exchange(force_circuit_ensure_, false) || request.exclude_direct;
  if (!params.offerer) {
    // H013: the caller starts only once our CallAccept crossed its inbox — wait for it, until it tells
    // us it gave up (OnPeerGaveUpReaching), the link comes up, or this hold ends.
    request.await_hold_ms = answerer_await_hold_ms_;
  }
  return request;
}

void CallDirectPath::ApplyReachPolicy(mesh::PeerReachRequest& request, const std::string& call_id) const {
  const LivePathPolicy policy = PathPolicyFor(call_id);
  request.exclude_direct = policy.relay_only;
  request.allow_punch = policy.punch_at_start;
  // An anchor pair's offerer builds the circuit beside its dial; a re-anchor too — the call is silent meanwhile. Await
  // has no dial to race.
  request.race_circuit = policy.race_circuit_at_start && request.mode == mesh::PeerReachMode::Reach;
  if (request.mode == mesh::PeerReachMode::Reach && advertised_relays_) {
    // H013: the answerer said where it is parked; V070: the caller did, on its invite. Their relays go first.
    request.advertised_relays = advertised_relays_(call_id);
  }
}

LivePairConnectHooks CallDirectPath::MakeConnectHooks(const std::string& call_id) {
  LivePairConnectHooks hooks;
  hooks.on_link_ready = [this](const mesh::PeerLinkKind kind) { reach_kind_ = kind; };
  hooks.on_finished = [this, call_id](LiveTransportRoe result) {
    if (DirectMediaReady()) {
      CommitDirectConnected(call_id);
      return;
    }
    if (!result) {
      FailUnlessDirectRecovered(call_id, result.error().message);
    }
  };
  return hooks;
}

Roe<ByteVector> CallDirectPath::LoadActiveMediaKey(const std::string& call_id) const {
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return Error("call session not found");
  }
  auto key = media_keys_.LoadEpochKey(call_id, (*session)->media_epoch);
  if (!key) {
    return key.error();
  }
  if (!key->has_value()) {
    return Error("call media key not ready");
  }
  return **key;
}

Roe<void> CallDirectPath::BeginSession(const std::string& call_id, const std::string& peer_identity, bool offerer) {
  if (arming_.IsBound() && arming_.direct_ops_allowed && !arming_.direct_ops_allowed()) {
    log().info << "BeginSession skipped (direct not armed) call_id=" << pp::logging::LogId(call_id)
               << " arming=" << (arming_.arming_debug_name ? arming_.arming_debug_name() : "?");
    return Error("direct path not armed");
  }
  auto key = LoadActiveMediaKey(call_id);
  if (!key) {
    log().warning << "BeginSession LoadActiveMediaKey failed call_id=" << pp::logging::LogId(call_id)
                  << " role=" << (offerer ? "offerer" : "answerer") << " err=" << key.error().message;
    return key.error();
  }
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return Error("call session not found");
  }
  const uint32_t media_epoch = (*session)->media_epoch;

  ResetDirectSessionState(call_id, peer_identity, offerer);
  const bool keep_inbound = StopPriorDirectAttempt(offerer);
  log().info << "CallMedia BeginSession role=" << (offerer ? "offerer" : "answerer")
             << " call_id=" << pp::logging::LogId(call_id) << " peer=" << pp::logging::LogId(peer_identity)
             << " epoch=" << media_epoch << " keep_inbound=" << (keep_inbound ? 1 : 0);
  ParkOnBootstrapSeed();
  if (auto started = StartDirectEngine(call_id); !started) {
    return started;
  }
  if (keep_inbound && DirectMediaReady()) {
    log().info << "Media started with existing inbound stream call_id=" << pp::logging::LogId(call_id)
               << " role=" << (offerer ? "offerer" : "answerer");
    CommitDirectConnected(call_id);
    return {};
  }
  if (keep_inbound) {
    // Inbound bundle still in hello / AwaitingMedia: keep it (no Detach) and let the connect
    // sequence join it — ConnectAsync → StartLink adopts and succeeds only at MediaReady.
    log().info << "Media start joins inbound stream still in handshake call_id=" << pp::logging::LogId(call_id)
               << " role=" << (offerer ? "offerer" : "answerer");
  }
  StartDirectConnect(call_id, peer_identity, offerer, media_epoch, *key);
  if (!offerer) {
    DialCallerAtAccept(call_id, peer_identity); // V070 2: beside the wait — whichever link lands first carries the call
  }
  mesh_connect_missing_mic_ = false;
  reports_.Emit(direct_report::Changed{call_id_});
  return {};
}

void CallDirectPath::ResetDirectSessionState(const std::string& call_id, const std::string& peer_identity,
                                             bool offerer) {
  reports_.Emit(direct_report::MediaAttempted{call_id});
  media_peer_identity_ = peer_identity;
  session_offerer_ = offerer;
  direct_connected_at_ms_ = 0;
  stream_gone_since_ms_ = 0;
  peer_ended_ = false;
  accept_on_leg_sent_ = false;
  // Otherwise keep what an inbound hello of this session bound; stop / teardown clear it between calls.
  if (peer_identity.rfind("account:", 0) == 0) {
    receive_->remote_stream.store(session_.StreamIdOf(peer_identity), std::memory_order_release);
  }
  audio_seq_.store(0);
  audio_instance_.store(mesh::NewMediaSenderInstance()); // a restarted numbering is a new sender instance
  ClearMediaFailure();
}

bool CallDirectPath::StopPriorDirectAttempt(bool offerer) {
  // Answerer may already have accepted inbound hello (key landed first). Offerer must NOT Detach:
  // answerer-only dial often negotiates the stream before BeginSession runs on the offerer
  // (dogfood: Detach raced inbound → phone never read hello → "Failed to read call-media frame header").
  const bool keep_inbound = direct_.IsActive();
  const bool restarting = engine_->Runs() || pair_.InFlight();
  if (engine_->Runs()) {
    StopOwnEngine("prior direct attempt");
  }
  if (!offerer && !keep_inbound) {
    direct_.Detach(call_id_);
  }
  // Abort in-flight Connect from a prior BeginSession (Kick thrash used to Stop without bumping).
  if (restarting && !keep_inbound) {
    AbortConnectSequence();
  }
  return keep_inbound;
}

void CallDirectPath::ParkOnBootstrapSeed() {
  // Both roles park on org seed: answerer reverse-dial makes the *offerer* the circuit target
  // (dogfood 997c1c6f). Reserve keeps a Connected PeerLink so peer-id-only StartBridge can
  // EnsureAssociation without dialing into NAT / requiring a dial-book MA. Single entry —
  // ReserveOnBootstrapSeeds registers + associates (do not also Warm in parallel).
  if (seed_reserve_) {
    seed_reserve_();
    ArmReserveRenewal();
  } else if (seed_warm_) {
    seed_warm_();
  }
}

Roe<void> CallDirectPath::StartDirectEngine(const std::string& call_id) {
  const uint64_t send_gen = connect_generation_.load(std::memory_order_acquire);
  CallMedia* call_media = host_.CallMediaOf(call_id);
  if (!call_media) {
    return Error("no live call for media " + call_id);
  }
  auto started = call_media->StartEngine(CallMediaPath::Direct, [this, send_gen](const MediaPacket& pkt) {
    if (!mesh::IsAudioChannel(pkt.channel_id) && !mesh::IsVideoChannel(pkt.channel_id)) {
      return;
    }
    // SoftMigrate ReleaseDirectTransport bumps connect_generation_ before Detach.
    if (connect_generation_.load(std::memory_order_acquire) != send_gen) {
      return;
    }
    // Audio is renumbered here (its own counter and instance); video keeps the engine's seq and instance.
    const bool audio = mesh::IsAudioChannel(pkt.channel_id);
    const uint32_t seq = audio ? (audio_seq_.fetch_add(1) + 1) : pkt.seq;
    const uint64_t instance = audio ? audio_instance_.load(std::memory_order_acquire) : pkt.instance;
    // The capture time stays the engine's: one clock, whichever instance numbers the frames.
    (void)direct_.SendMedia(static_cast<uint8_t>(pkt.channel_id), pkt.payload, seq, pkt.mark, instance, pkt.capture_ts);
  });
  if (!started) {
    return started;
  }
  // A started engine is a fresh attempt: a failure surfaced before it no longer stands. Connected
  // waits for the direct stream (CommitDirectConnected).
  ClearMediaFailure();
  reports_.Emit(direct_report::Changed{call_id_});
  return {};
}

void CallDirectPath::StartDirectConnect(const std::string& call_id, const std::string& peer_identity, bool offerer,
                                        uint32_t media_epoch, const ByteVector& media_key) {
  LivePairConnectParams params;
  params.peer_key = peer_identity;
  params.session_id = call_id;
  params.media_epoch = media_epoch;
  params.media_key = media_key;
  params.frame_context = CallMediaPairContext(call_id); // calls' wire: live's bundle seals under it
  params.offerer = offerer;
  params.relay_only = PathPolicyFor(call_id).relay_only; // the mesh's paths hold it on every path
  // Prefer mesh PeerId for OpenChannel. Account: may be "dialable" via a stale alias while the
  // Connected PeerLink lives under PeerId (dogfood 7bd62: AssociationNotReady forever).
  if (peer_identity.rfind("account:", 0) == 0) {
    // Account → PeerId is roster knowledge (here); which key the mesh can dial is link knowledge.
    if (auto mapped = host_.MeshPeerIdForAccount(peer_identity);
        mapped && mapped->has_value() && !mapped->value().empty()) {
      params.peer_key = reach_.PreferDialKey(peer_identity, **mapped);
    } else {
      log().info << "CallMedia dial key account (no PeerId map) account=" << pp::logging::LogId(peer_identity);
    }
  }
  // V049 / B31: both roles dial immediately (simultaneous open). CallMediaDirect claims one
  // stream and elects under A026; inbound still wins if it lands first (keep_inbound).
  ApplyPathPolicyToTransport(call_id);
  LivePairConnectRequest request;
  request.reach = BuildReachRequest(params);
  request.params = std::move(params);
  request.callbacks = MakeBundleCallbacks(call_id, session_.StreamIdOf(peer_identity), "Call-media");
  session_.ConnectPair(std::move(request), MakeConnectHooks(call_id)); // the session's pair, as calls asked
}

Roe<void> CallDirectPath::StartMediaAsOfferer(const std::string& call_id, const std::string& peer_identity) {
  return BeginSession(call_id, peer_identity, true);
}

Roe<void> CallDirectPath::StartMediaAsAnswerer(const std::string& call_id, const std::string& peer_identity) {
  return BeginSession(call_id, peer_identity, false);
}

void CallDirectPath::ScheduleDirectStart(const std::string& call_id, const std::string& peer_identity,
                                         const bool offerer) {
  if (!ForThisCall(call_id, "ScheduleDirectStart")) {
    return;
  }
  if (offerer) {
    ScheduleStartMediaAsOfferer(call_id, peer_identity);
  } else {
    ScheduleStartMediaAsAnswerer(call_id, peer_identity);
  }
}

void CallDirectPath::ScheduleStartMediaAsOfferer(const std::string& call_id, const std::string& peer_identity) {
  // Mark before UI hop so CallController orphan auto-Leave cannot race CallAccept→Active.
  reports_.Emit(direct_report::MediaAttempted{call_id});
  outbox_.Emit(direct_event::StartOfferer{call_id, peer_identity});
}

void CallDirectPath::RunOffererStart(const std::string& call_id, const std::string& peer_identity) {
  if (!DirectArmed()) {
    log().info << "StartMediaAsOfferer skip: the 1:1 path is not armed call_id=" << pp::logging::LogId(call_id);
    return;
  }
  Step(LivePathEvent::Connect, call_id, peer_identity);
  if (!PairPath().Is(LiveSessionPath::State::Connecting)) {
    return;
  }
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    log().info << "StartMediaAsOfferer skip: no session call_id=" << pp::logging::LogId(call_id);
    Step(LivePathEvent::Stop, call_id, peer_identity);
    return;
  }
  if ((*session)->state == CallSessionState::Ended) {
    log().info << "StartMediaAsOfferer skip: session ended call_id=" << pp::logging::LogId(call_id);
    Step(LivePathEvent::Stop, call_id, peer_identity);
    return;
  }
  if (engine_->Runs()) {
    log().info << "StartMediaAsOfferer skip: media already active call_id=" << pp::logging::LogId(call_id);
    return;
  }
  log().info << "StartMediaAsOfferer call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_identity);
  pair_.ResetTxOnly(); // a fresh start (an escalation's restart keeps its "escalated once")
  if (auto started = StartMediaAsOfferer(call_id, peer_identity); !started) {
    log().warning << "StartMediaAsOfferer failed: " << started.error().message;
    SurfaceConnectFailed(call_id, started.error().message, /*stop_media=*/true);
  }
}

void CallDirectPath::ScheduleStartMediaAsAnswerer(const std::string& call_id, const std::string& peer_identity) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  reports_.Emit(direct_report::MediaAttempted{call_id});
  RunAnswererStart(call_id, peer_identity);
}

void CallDirectPath::RunAnswererStart(const std::string& call_id, const std::string& peer_identity) {
  log().info << "ScheduleStartMediaAsAnswerer call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_identity);
  // The owner armed the call for the 1:1 path before starting it here (calls down).
  if (!DirectArmed()) {
    log().info << "ScheduleStartMediaAsAnswerer skip: the 1:1 path is not armed call_id="
               << pp::logging::LogId(call_id);
    return;
  }
  Step(LivePathEvent::Connect, call_id, peer_identity);
  if (!PairPath().Is(LiveSessionPath::State::Connecting)) {
    return;
  }
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value() || (*session)->state == CallSessionState::Ended) {
    log().info << "ScheduleStartMediaAsAnswerer skip (no active session) call_id=" << pp::logging::LogId(call_id)
               << " has_session=" << (session && session->has_value() ? 1 : 0)
               << " state=" << (session && session->has_value() ? static_cast<int>((*session)->state) : -1);
    Step(LivePathEvent::Stop, call_id, peer_identity);
    return;
  }
  if (engine_->Runs()) {
    log().info << "ScheduleStartMediaAsAnswerer skip (already active) call_id=" << pp::logging::LogId(call_id)
               << " engine=" << (engine_->Runs() ? 1 : 0) << " direct=" << (direct_.IsActive() ? 1 : 0);
    return;
  }
  if (auto key = LoadActiveMediaKey(call_id); !key) {
    // LS009 change 2: the key rides the invite. A keyless invite (an older app whose key store failed) has none
    // coming: the call cannot connect.
    log().warning << "ScheduleStartMediaAsAnswerer no media key call_id=" << pp::logging::LogId(call_id)
                  << " err=" << key.error().message;
    SurfaceConnectFailed(call_id, "no media key: the invite carried none", /*stop_media=*/false);
    return;
  }
  log().info << "ScheduleStartMediaAsAnswerer BeginSession StartDuplex call_id=" << pp::logging::LogId(call_id);
  pair_.ResetTxOnly(); // a fresh start (an escalation's restart keeps its "escalated once")
  if (auto started = StartMediaAsAnswerer(call_id, peer_identity); !started) {
    log().warning << "StartMediaAsAnswerer failed: " << started.error().message;
    SurfaceConnectFailed(call_id, started.error().message, /*stop_media=*/true);
  } else {
    log().info << "answerer StartDuplex ok call_id=" << pp::logging::LogId(call_id)
               << " direct=" << (direct_.IsActive() ? 1 : 0) << " engine=" << (engine_->Runs() ? 1 : 0);
  }
}

void CallDirectPath::StopMeshMedia(const std::string& call_id) {
  // Bridge state, the connect sequence and MediaEngine::Stop (SDL capture — CALLS.md) are
  // calls-owner only; every stop reaches here through the owner's events.
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (!call_id.empty() && !ForThisCall(call_id, "StopMeshMedia")) {
    return;
  }
  receive_->remote_stream.store(0, std::memory_order_release); // the next call binds its own
  // Abort any Connect sequence before Detach — LeaveCall can run while Connect is mid-dial.
  reach_.AbortCircuitAttempts();
  Step(LivePathEvent::Stop, call_id, media_peer_identity_);
  AbortConnectSequence();
  CancelDirectHealthTimer();
  CancelReserveRenewal();
  CancelDirectUpgrade();
  CancelRelayStandby();
  CancelEscalateReach();
  CancelReanchor();
  CancelAnswererDial();
  const std::string peer = media_peer_identity_;
  reach_.ReleasePeer(peer);
  if (!control_peer_.empty()) {
    reach_.ReleasePeer(std::exchange(control_peer_, std::string{})); // the link kept for control goes with the media
  }
  if (CallOverHere()) {
    direct_.HangUp(call_id_); // K014: the peer hears `bye` — the close that follows is the call's end
  } else {
    direct_.Detach(call_id_); // the call stays open (a failed connect, a restart): a lost path to the peer
  }
  media_peer_identity_.clear();
  reach_kind_ = mesh::PeerLinkKind::Unknown;
  force_circuit_ensure_ = false;
  session_offerer_ = false;
  direct_connected_at_ms_ = 0;
  stream_gone_since_ms_ = 0;
  peer_ended_ = false;
  accept_on_leg_sent_ = false;
  pair_.ResetTxOnly();
  ClearMediaFailure();

  // This call's media only (V057): another call's leftover is the device's to stop (the seat and
  // LiveCallMedia::StopMediaExcept, before a call takes media — dogfood cbe535). The call's media
  // stops whatever the engine still runs.
  if (!engine_->Runs()) {
    return;
  }
  log().info << "StopMeshMedia stopping engine call_id=" << pp::logging::LogId(call_id_)
             << " leave=" << pp::logging::LogId(call_id);
  StopOwnEngine("stop mesh media");
}

CallMedia* CallDirectPath::CallMediaFor(const std::string& call_id) {
  // Quietly null for a call not admitted here (a leftover engine id): nothing to ask about it.
  return !call_id.empty() && host_.LiveCallOf(call_id) ? host_.CallMediaOf(call_id) : nullptr;
}

bool CallDirectPath::CallOverHere() const {
  const LiveCall* call = host_.LiveCallOf(call_id_);
  return !call || !call->IsOpen() || call->IsLeaving(); // being left: its stop is the call's end
}

bool CallDirectPath::MediaConnected(const std::string& call_id) {
  return direct_connected_at_ms_ > 0 || HopAttachedFor(call_id);
}

bool CallDirectPath::HopAttachedFor(const std::string& call_id) {
  CallMedia* call_media = CallMediaFor(call_id);
  return call_media && call_media->HopAttached();
}

void CallDirectPath::StopOwnEngine(const char* why) {
  if (CallMedia* call_media = CallMediaFor(call_id_)) {
    call_media->StopEngine(why);
    return;
  }
  // The call is gone from LiveCalls (its media is being dropped): nothing of it to stop here.
  log().info << "engine stop without a live call call_id=" << pp::logging::LogId(call_id_) << " (" << why << ")";
}

void CallDirectPath::ReleaseDirectTransport() {
  if (seat_.IsBound()) {
    ReleaseDirectTransport(seat_.current_token());
    return;
  }
  ReleaseDirectTransportBody();
}

void CallDirectPath::ReleaseDirectTransport(const LiveMediaClaim::Token& token) {
  if (seat_.IsBound()) {
    if (!seat_.allows_path_op(token)) {
      log().info << "ReleaseDirectTransport skip (token not bound) call_id=" << pp::logging::LogId(token.session_id)
                 << " bound=" << pp::logging::LogId((seat_.bound_call_id ? seat_.bound_call_id() : ""));
      return;
    }
  }
  ReleaseDirectTransportBody();
}

void CallDirectPath::ReleaseDirectTransportBody() {
  // SoftMigrate: drop 1:1 transport; keep MediaEngine capture feeding media_relay.
  Step(LivePathEvent::Release, call_id_, media_peer_identity_);
  AbortConnectSequence();
  CancelDirectHealthTimer();
  // The pair's media goes (the bundle); its link stays for the call's control (LS009 change 4: direct-first beats the
  // inbox) until the call's media stops.
  control_peer_ = media_peer_identity_;
  direct_.Detach(call_id_);
  media_peer_identity_.clear();
  reach_kind_ = mesh::PeerLinkKind::Unknown;
  inbound_deferred_peer_id_.clear();
  receive_->remote_stream.store(0, std::memory_order_release);
  // Do not clear the remote audio tracks here — SoftMigrate+2s would wipe live media_relay tracks
  // that already replaced 1:1 (dogfood: streams look healthy then Moto silent on PreferLocal).
  // 1:1 on_audio is already ignored once the hop is attached; stream_id==1 is dropped in engine.
  ClearMediaFailure();
  // The hop's attach completion reports the call live (LiveCall Status) — not ReleaseDirect alone.
  if (engine_->Runs() && session_.Path().Is(LiveSessionPath::State::Live)) {
    // Released after the relay's seat carries (not a take that superseded a pair still connecting: LS009 change 7).
    reports_.Emit(direct_report::Connected{call_id_});
  }
  reports_.Emit(direct_report::Changed{call_id_});
}

void CallDirectPath::NotePeerIdRelayMapping(const std::string& peer_id, const std::string& relay_identity) {
  if (peer_id.empty() || relay_identity.rfind("account:", 0) != 0) {
    return;
  }
  if (inbound_deferred_peer_id_.empty() || inbound_deferred_peer_id_ != peer_id) {
    return;
  }
  media_peer_identity_ = relay_identity;
  const uint32_t stream = session_.StreamIdOf(relay_identity);
  receive_->remote_stream.store(stream, std::memory_order_release);
  log().info << "Inbound call-media mapping from CallAccept/Invite stream_id=" << stream
             << " peer_id=" << pp::logging::LogId(peer_id) << " account=" << pp::logging::LogId(relay_identity);
}

void CallDirectPath::DetachReach() {
  SetReachDeps({});
  SetConnectDiagProbe({}); // it reads the dial registry the reach just let go
}

void CallDirectPath::AttachReach(const CallDirectPathDeps& deps) {
  SetReachDeps(deps.Reach());
  SetConnectDiagProbe(deps.diag_env);
  SetSeedWarm(deps.seed_warm);
  SetSeedReserve(deps.seed_reserve);
  SetSeedParkAwait(deps.seed_park_await);
  SetAdvertisedRelaysProvider(deps.advertised_relays);
}

CallDirectPathStatus CallDirectPath::Status() const {
  CallDirectPathStatus out;
  out.media_path_kind = MediaPathKind();
  out.link = MediaLinkCounters();
  out.connect_inflight = IsConnectWorkerInflight();
  return out;
}

void CallDirectPath::PrepareForTeardown(int /*timeout_ms*/) {
  // Its owner is stopping: no more arming / seat asks back into it.
  arming_ = {};
  seat_ = {};
  receive_->remote_stream.store(0, std::memory_order_release);
  reach_.AbortCircuitAttempts();
  const bool ran = PairPath().Runs() || engine_->RunsOn(LivePathKind::Pair); // this path ran the call's media
  Step(LivePathEvent::Stop, call_id_, media_peer_identity_);
  AbortConnectSequence();
  pair_.Shutdown();
  CancelDirectHealthTimer();
  CancelReserveRenewal();
  CancelDirectUpgrade();
  CancelRelayStandby();
  CancelEscalateReach();
  CancelReanchor();
  CancelAnswererDial();
  const std::string peer = media_peer_identity_;
  reach_.ReleasePeer(peer);
  if (!control_peer_.empty()) {
    reach_.ReleasePeer(std::exchange(control_peer_, std::string{})); // the link kept for control goes with the media
  }
  direct_.Detach(call_id_);
  media_peer_identity_.clear();
  ClearMediaFailure();

  if (ran && engine_->Runs()) {
    StopOwnEngine("1:1 stop");
  }
}

} // namespace pp::calls
