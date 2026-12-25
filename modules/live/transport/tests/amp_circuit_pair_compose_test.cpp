#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "live/LiveBundleLogic.h"
#include "live/transport/LivePairLegs.h"
#include "live/transport/LivePathsTransport.h"
#include "live/transport/LivePathLogic.h"
#include "live/transport/LivePathPort.h"
#include "live/transport/LivePaths.h"
#include "live/LivePairSessionLogic.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "amp/link/Types.h"
#include "mesh/testing/mesh_triple_harness.h"

#include <gtest/gtest.h>
#include <type_traits>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

struct LinkCompletion {
  std::atomic<bool> finished{false};
  Roe<void> result = Error("pending");
  /** A connect's code (LiveTransportErr::Ok on success or for a migration result). */
  LiveTransportErr code = LiveTransportErr::Ok;

  /** Takes a connect's coded result or a migration's plain one. */
  auto Fn() {
    return [this](auto r) {
      if constexpr (std::is_same_v<decltype(r), LiveTransportRoe>) {
        code = r ? LiveTransportErr::Ok : r.error().GetCode();
      }
      result = r ? Roe<void>() : Roe<void>(Error(r.error().message));
      finished.store(true, std::memory_order_release);
    };
  }

  void PumpUntilDone(mesh::test::AmpMeshTripleHarness& harness, const size_t max_rounds = 2500) {
    harness.PumpUntil([this] { return finished.load(std::memory_order_acquire); }, max_rounds);
    ASSERT_TRUE(finished.load(std::memory_order_acquire)) << "leg completion timed out";
  }
};

/**
 * A has no ADP path to B; 1:1 call-media uses nested Session over Amp circuit ([A024]).
 */
/** The failure a mesh completion carries for `Result` (pp-cpp-mesh docs/ERRORS.md). */
template <typename Result>
struct WaitFailure {
  using type = Error;
};
template <>
struct WaitFailure<mesh::CircuitTunnelBridgeResult> {
  using type = mesh::CircuitClientCoordinator::Failure;
};

/** The Connected links `runtime` has to `peer_id` (direct and relayed). */
size_t ConnectedLinks(pp::amp::AmpRuntime& runtime, const std::string& peer_id) {
  size_t connected = 0;
  for (const pp::amp::LinkSnapshotEx& link : runtime.LinksOfPeer(peer_id)) {
    connected += link.base.phase == pp::amp::PeerLinkPhase::Connected ? 1 : 0;
  }
  return connected;
}

class AmpCircuitPairComposeTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);

    // A↔R and R↔B only — A must not dial B directly.
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("a", harness_->ma_a)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("relay", harness_->ma_r)));

    harness_->runtime_a->EnableNestedCarrierAccept(true);
    harness_->runtime_b->EnableNestedCarrierAccept(true);

    hops_ = std::make_unique<mesh::AmpCircuitHopRegistry>();
    circuit_r_ = std::make_unique<mesh::CircuitRelayServer>(*harness_->runtime_r);
    circuit_a_ = std::make_unique<mesh::CircuitClientCoordinator>(*harness_->runtime_a);
    a_call_ = MakeLegs(*harness_->runtime_a);
    b_call_ = MakeLegs(*harness_->runtime_b);

    circuit_r_->Start();
    circuit_r_->SetServeInbound(true);
    circuit_a_->Start();
    a_call_->Start();
    b_call_->Start();
  }

  void TearDown() override {
    if (a_call_) {
      a_call_->Stop();
    }
    if (b_call_) {
      b_call_->Stop();
    }
    if (circuit_a_) {
      circuit_a_->Stop();
    }
    if (circuit_r_) {
      circuit_r_->Stop();
    }
    a_call_.reset();
    b_call_.reset();
    circuit_a_.reset();
    circuit_r_.reset();
    hops_.reset();
    harness_.reset();
  }

  /** Legs on `runtime`: its live paths through Amp's port, timed on the harness's clock. */
  std::unique_ptr<LivePairLegs> MakeLegs(pp::amp::AmpRuntime& runtime, const LivePathTimers& timers = {}) {
    LivePaths::Options options;
    options.timers = timers;
    options.timer_clock = harness_->clock.get();
    return std::make_unique<LivePairLegs>(
        LivePaths::Create(runtime.Guest(), AmpLivePathPort(runtime.Guest(), LivePathsTransport::Protocol()), options),
        runtime.Guest(), *harness_->clock);
  }

  template <typename Result>
  struct Wait {
    using Failure = typename WaitFailure<Result>::type;
    using RoeT = pp::ResultOrError<Result, Failure>;
    std::atomic<bool> done{false};
    RoeT result = Pending();

    static Failure Pending() {
      Failure pending;
      pending.message = "pending";
      return pending;
    }

    std::function<void(RoeT)> Fn() {
      return [this](RoeT r) {
        result = std::move(r);
        done.store(true, std::memory_order_release);
      };
    }

    pp::amp::LinkCb LinkFn() {
      return [this](pp::amp::LinkRoe r) {
        if (r) {
          result = Roe<void>();
        } else {
          result = Error(r.error().message);
        }
        done.store(true, std::memory_order_release);
      };
    }

    void PumpUntilDone(mesh::test::AmpMeshTripleHarness& harness, const size_t max_rounds = 2000) {
      harness.PumpUntil([this] { return done.load(std::memory_order_acquire); }, max_rounds);
      ASSERT_TRUE(done.load(std::memory_order_acquire));
    }
  };

  /**
   * @param peer_id_only when true, omit target_multiaddr (hop must already know B — warm path).
   * @param override_multiaddr when set (and not peer_id_only), send this MA to the hop (poison probe).
   */
  Roe<void> EstablishNestedPairPath(bool peer_id_only = false, const std::string& override_multiaddr = {}) {
    mesh::CircuitBridgeTarget target;
    target.target_peer_id = harness_->peer_id_b;
    if (!peer_id_only) {
      target.target_multiaddr = override_multiaddr.empty() ? harness_->ma_b : override_multiaddr;
    }
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;

    Wait<mesh::CircuitTunnelBridgeResult> bridge_wait;
    auto tunnel_id = circuit_a_->StartBridge("relay", target, {}, {}, bridge_wait.Fn(), 8000);
    if (!tunnel_id) {
      return Error("start bridge failed");
    }
    bridge_wait.PumpUntilDone(*harness_);
    if (!bridge_wait.result) {
      return Error(bridge_wait.result.error().message);
    }
    if (!bridge_wait.result->session) {
      return Error("bridge without a session");
    }

    Wait<void> nested_wait;
    harness_->runtime_a->EstablishNestedOverCarrier(harness_->peer_id_b, bridge_wait.result->session, true,
                                                    nested_wait.LinkFn());
    nested_wait.PumpUntilDone(*harness_);
    if (!nested_wait.result) {
      return nested_wait.result.error();
    }
    if (!harness_->runtime_a->IsConnected(harness_->peer_id_b)) {
      return Error("nested link not connected on A");
    }
    (void)hops_->Install(harness_->peer_id_b, "relay", pp::amp::kAmpCircuitCarrierProtocolId,
                         bridge_wait.result->session, tunnel_id);
    return {};
  }

  std::unique_ptr<mesh::test::AmpMeshTripleHarness> harness_;
  std::unique_ptr<mesh::AmpCircuitHopRegistry> hops_;
  std::unique_ptr<mesh::CircuitRelayServer> circuit_r_;
  std::unique_ptr<mesh::CircuitClientCoordinator> circuit_a_;
  std::unique_ptr<LivePairLegs> a_call_;
  std::unique_ptr<LivePairLegs> b_call_;
};

// K003 end to end: the bridge request carries `standby_priority`; the relay refuses a standby
// circuit once its (priority-scaled) capacity is used, while higher priorities still get in.
TEST_F(AmpCircuitPairComposeTest, RelayRefusesStandbyCircuitsLowestPriorityFirst) {
  circuit_r_->SetStandbyLimits(/*max_standby=*/2, /*max_per_dialer=*/4); // Low: < 1, High: < 2
  const auto bridge = [&](mesh::CircuitStandbyPriority priority) {
    mesh::CircuitBridgeTarget target;
    target.target_peer_id = harness_->peer_id_b;
    target.target_multiaddr = harness_->ma_b;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    target.standby_priority = priority;
    Wait<mesh::CircuitTunnelBridgeResult> wait;
    EXPECT_TRUE(circuit_a_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000));
    wait.PumpUntilDone(*harness_);
    if (!wait.result) {
      return std::string("error: ") + wait.result.error().message;
    }
    return std::string("ok");
  };
  EXPECT_EQ(bridge(mesh::CircuitStandbyPriority::Low), "ok");
  EXPECT_NE(bridge(mesh::CircuitStandbyPriority::Low).find("standby refused"), std::string::npos) << "Low: half full";
  EXPECT_EQ(bridge(mesh::CircuitStandbyPriority::High), "ok") << "High still fits";
  EXPECT_EQ(bridge(mesh::CircuitStandbyPriority::None), "ok") << "a primary circuit is never refused for standby load";
}

// Hard-lab flip (teardown hang): a bridge request whose send fails at once closes the channel
// inline, and the channel's closed callback takes the coordinator's lock — the client used to send
// while holding it and the I/O thread deadlocked on itself. The bridge must fail, not hang.
TEST_F(AmpCircuitPairComposeTest, BridgeRequestThatCannotBeSentFailsInsteadOfDeadlocking) {
  mesh::CircuitBridgeTarget target;
  target.target_peer_id = harness_->peer_id_b;
  target.target_multiaddr = std::string(8 * 1024 * 1024, 'x'); // over every channel's size limit
  target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
  Wait<mesh::CircuitTunnelBridgeResult> wait;
  ASSERT_TRUE(circuit_a_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000));
  wait.PumpUntilDone(*harness_);
  const bool bridged = static_cast<bool>(wait.result);
  EXPECT_FALSE(bridged) << "an unsendable request cannot bridge";
}

TEST_F(AmpCircuitPairComposeTest, CircuitNestedHelloAndEncryptedAudioRoundTrip) {
  ASSERT_FALSE(harness_->runtime_a->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
  ASSERT_FALSE(harness_->runtime_a->IsConnected(harness_->peer_id_b));

  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;
  ASSERT_TRUE(harness_->runtime_a->IsConnected(harness_->peer_id_b));
  ASSERT_TRUE(!harness_->runtime_b->LinksOfPeer(harness_->peer_id_a).empty());

  const std::string session_id = "call-amp-circuit-nested";
  ByteVector media_key(32, 0x42);

  std::mutex mu;
  std::condition_variable cv;
  bool answerer_connected = false;
  bool got_audio = false;
  std::vector<uint8_t> received;

  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] {
      std::lock_guard lock(mu);
      answerer_connected = true;
      cv.notify_one();
    };
    cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
      std::lock_guard lock(mu);
      received = opus;
      got_audio = true;
      cv.notify_one();
    };
  }));

  LivePairConnectParams params;
  params.peer_key = harness_->peer_id_b;
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  std::atomic<bool> offerer_connected{false};
  LivePairCallbacks cbs;
  cbs.on_connected = [&] {
    offerer_connected.store(true, std::memory_order_release);
    cv.notify_one();
  };

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 8000);
  ASSERT_TRUE(leg_id);

  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;

  harness_->PumpUntil([&] { return answerer_connected && offerer_connected.load(std::memory_order_acquire); }, 2500);
  ASSERT_TRUE(answerer_connected);
  ASSERT_TRUE(offerer_connected.load(std::memory_order_acquire));

  const std::vector<uint8_t> opus = {0xca, 0xfe, 0xba, 0xbe};
  auto sent = a_call_->SendAudio(leg_id, opus, 1, 0);
  ASSERT_TRUE(sent) << sent.error().message;

  harness_->PumpUntil([&] { return got_audio; }, 2500);
  EXPECT_EQ(received, opus);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
  // Path label truth: both ends report the relay carrier (answerer showed "Punched" — dogfood 2026-09-24).
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  // A relayed call's link figures are those of the association to the relay under the carrier.
  EXPECT_TRUE(a_call_->ActiveLinkCounters().available);
  EXPECT_TRUE(b_call_->ActiveLinkCounters().available);

  a_call_->DetachLink(leg_id);
  harness_->PumpUntil([&] { return a_call_->Phase() == LivePairSessionPhase::Idle; }, 500);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
}

// Callee side: B's own dial to A's dead address holds A's dial key when A's relay carrier arrives, so the accepted
// carrier is not aliased under it. B's call leg opens on that carrier instead of waiting on the dead dial until the
// call times out.
TEST_F(AmpCircuitPairComposeTest, LinkOpensOnTheCarrierWhileADeadDialHoldsTheKey) {
  const std::string dead = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness_->peer_id_a;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint(harness_->peer_id_a, dead)));
  harness_->runtime_b->EnsureAssociation(harness_->peer_id_a, [](pp::amp::LinkRoe) {});
  harness_->PumpAll();

  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;
  const pp::amp::LinkSnapshotEx keyed = harness_->runtime_b->SnapshotByDialKey(harness_->peer_id_a);
  ASSERT_TRUE(keyed.transport != pp::amp::TransportClass::Carrier &&
              keyed.base.phase != pp::amp::PeerLinkPhase::Connected)
      << "the dead dial still holds the key";
  const pp::amp::LinkSnapshotEx carrier =
      harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a, pp::amp::TransportClass::Carrier);
  ASSERT_TRUE(carrier.transport == pp::amp::TransportClass::Carrier &&
              carrier.base.phase == pp::amp::PeerLinkPhase::Connected);

  const ByteVector media_key(32, 0x42);
  a_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks&) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = "call-235";
    params.offerer = true;
  }));
  LivePairConnectParams params;
  params.peer_key = harness_->peer_id_a;
  params.session_id = "call-235";
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = false;
  LinkCompletion leg_done;
  const LiveLinkId leg_id = b_call_->StartLink(params, {}, leg_done.Fn(), 8000);
  ASSERT_TRUE(leg_id);
  // Far fewer rounds than the dead dial's give-up: only the carrier can settle this.
  harness_->PumpUntil([&] { return leg_done.finished.load(std::memory_order_acquire); }, 600);
  ASSERT_TRUE(leg_done.finished.load(std::memory_order_acquire)) << "the leg waited on the dead dial";
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  b_call_->DetachLink(leg_id);
}

// Dogfood 2026-09-24 (call-path-resilience k0 red test): call rides the relay carrier, a direct
// (punched) link to the same peer comes up, then the relay path goes silent. Design (K001/K002,
// M4/M5): media continues on the direct path. Today the leg is pinned to the carrier mux and
// tears down with "amp call-media: peer link lost". Enable when k3/k4 land.
// k0's red test, green since k3-3: a relayed call whose peer becomes reachable over a direct link
// (a punch landed) moves there by itself; the relay then goes silent and the call does not notice.
TEST_F(AmpCircuitPairComposeTest, SessionSurvivesRelaySilenceWithDirectPath) {
  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;

  const std::string session_id = "call-relay-then-direct";
  ByteVector media_key(32, 0x42);
  std::atomic<bool> answerer_connected{false};
  std::mutex mu;
  std::vector<uint8_t> received;
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] { answerer_connected = true; };
    cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
      std::lock_guard lock(mu);
      received = opus;
    };
  }));

  LivePairConnectParams params;
  params.peer_key = harness_->peer_id_b;
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;
  std::atomic<bool> offerer_connected{false};
  LivePairCallbacks cbs;
  cbs.on_connected = [&] { offerer_connected.store(true, std::memory_order_release); };
  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 8000);
  ASSERT_TRUE(leg_id);
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  harness_->PumpUntil([&] { return answerer_connected.load() && offerer_connected.load(); }, 2500);
  ASSERT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed);

  // "Punch" succeeds: a direct ADP link A↔B now coexists with the nested carrier link (A026).
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b-direct", harness_->ma_b)));
  Wait<void> direct_wait;
  harness_->runtime_a->EnsureAssociation("b-direct", direct_wait.LinkFn());
  direct_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(direct_wait.result) << direct_wait.result.error().message;

  // The call moves onto it by itself (media flowing both ways, as in a call).
  uint32_t seq = 0;
  const auto send_both = [&] {
    (void)a_call_->SendAudio(leg_id, {0x01}, ++seq, 0);
    (void)b_call_->SendAudio(b_call_->PrimaryLinkId(), {0x02}, seq, 0);
  };
  for (int i = 0; i < 400 && (a_call_->ActiveLinkKind() != LiveLinkKind::Direct ||
                              b_call_->ActiveLinkKind() != LiveLinkKind::Direct);
       ++i) {
    send_both();
    harness_->PumpAll();
  }
  ASSERT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Direct);
  ASSERT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Direct);

  // Relay goes silent (its sends dropped); run past the ADP liveness window on the Amp clock.
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(250);
    send_both();
    harness_->PumpAll();
  }

  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
  const std::vector<uint8_t> opus = {0x0d, 0x1e, 0xc7};
  auto sent = a_call_->SendAudio(leg_id, opus, ++seq, 0);
  ASSERT_TRUE(sent) << sent.error().message;
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return received == opus;
      },
      2500);
  std::lock_guard lock(mu);
  EXPECT_EQ(received, opus) << "audio must keep flowing on the direct path";
}

// A relayed call A (offerer) → B on the legs, where the call's session meets the live paths: the moves by kind
// (CallDirectPath's MigrateTo / AddStandby with a LiveLinkKind, as LivePathSpecs), the paths' events as the call's
// (on_path_lost, on_path_changed, a dropped call), a fresh hello for a reconnecting call, the bye. The paths' own
// mechanics — make-before-break, release, standby, failover, silence — are the live paths' (LivePathMigrationTest).
class LivePairOnPathsTest : public AmpCircuitPairComposeTest {
protected:
  /** Relayed call A (offerer) → B, plus (unless `with_direct` is false) a coexisting direct A↔B link. */
  void LiveRelayedSessionWithDirectLink(const bool with_direct = true) {
    // These tests move the call themselves (the automatic move has its own test).
    a_call_->SetAutoMigrateToDirect(auto_upgrade_);
    b_call_->SetAutoMigrateToDirect(auto_upgrade_);
    auto nested = EstablishNestedPairPath();
    ASSERT_TRUE(nested) << nested.error().message;
    b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
      params.media_key = key_;
      params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
      params.session_id = call_id_;
      params.media_epoch = 1;
      params.offerer = false;
      params.relay_only = answer_relay_only_; // the answerer's pair policy (the doorway's relay_only port)
      cbs.on_connected = [&] { b_connected_ = true; };
      cbs.on_media = [&](uint8_t channel, const LiveFrameInfo& info, const std::vector<uint8_t>&) {
        if (channel == 0) {
          std::lock_guard lock(mu_);
          b_seqs_.push_back(info.seq);
        }
      };
      cbs.on_path_changed = [&](LiveLinkKind kind) { b_path_ = kind; };
      cbs.on_path_lost = [&] { ++b_lost_; };
      cbs.on_failed = [&](const LiveTransportFailure& failure) {
        b_fail_code_ = failure.GetCode();
        b_failed_ = true;
      };
      cbs.on_remote_ended = [&] { ++b_ended_; };
    }));
    LivePairConnectParams params;
    params.peer_key = harness_->peer_id_b;
    params.session_id = call_id_;
    params.media_epoch = 1;
    params.media_key = key_;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.offerer = true;
    params.relay_only = relay_only_;
    LivePairCallbacks cbs;
    cbs.on_connected = [&] { a_connected_ = true; };
    cbs.on_path_changed = [&](LiveLinkKind kind) { a_path_ = kind; };
    cbs.on_path_lost = [&] { ++a_lost_; };
    cbs.on_failed = [&](const LiveTransportFailure& failure) {
      a_fail_code_ = failure.GetCode();
      a_failed_ = true;
    };
    cbs.on_remote_ended = [&] { ++a_ended_; };
    LinkCompletion leg_done;
    leg_ = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 8000);
    ASSERT_TRUE(leg_);
    leg_done.PumpUntilDone(*harness_);
    ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
    harness_->PumpUntil([&] { return b_connected_.load() && a_connected_.load(); }, 2500);
    ASSERT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
    if (with_direct) {
      ConnectDirectLink();
    }
  }

  /**
   * A hears B on the relay, the relay goes silent, and A redials on a direct link while B still holds the old path: the
   * redial is taken, `within` this long.
   */
  void RedialBeforeBNoticesTheOldPathsEnd(const std::chrono::seconds within) {
    LiveRelayedSessionWithDirectLink(/*with_direct=*/false);
    HearEachOther();
    ASSERT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
    harness_->io_r->SetDropRate(1.0); // the old path's close never reaches B: B learns of its end by silence
    a_call_->DetachLink(leg_);
    harness_->PumpAll();
    ConnectDirectLink();
    ASSERT_FALSE(b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting) << "B has noticed nothing yet";
    b_connected_ = false;
    LivePairConnectParams params;
    params.peer_key = "b-direct";
    params.session_id = call_id_;
    params.media_epoch = 1;
    params.media_key = key_;
    params.frame_context = "frames|pair";
    params.offerer = true;
    leg_ = a_call_->StartLink(params, {}, redial_.Fn(), static_cast<int>(within.count() * 1000) + 2000);
    ASSERT_TRUE(leg_);
    ASSERT_TRUE(PumpVirtualUntil([&] { return redial_.finished.load() && b_connected_.load(); }, within));
    ASSERT_TRUE(redial_.result) << "the fresh hello was refused: " << redial_.result.error().message;
    EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
    EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Direct);
    EXPECT_GE(b_lost_.load(), 1) << "told as a lost path first, as when the close comes first";
    EXPECT_FALSE(b_failed_.load());
  }

  /** Bring up the direct A↔B link ("b-direct" on A). */
  void ConnectDirectLink() {
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b-direct", harness_->ma_b)));
    Wait<void> direct_wait;
    harness_->runtime_a->EnsureAssociation("b-direct", direct_wait.LinkFn());
    direct_wait.PumpUntilDone(*harness_);
    ASSERT_TRUE(direct_wait.result) << direct_wait.result.error().message;
    const pp::amp::LinkSnapshotEx direct = harness_->runtime_a->SnapshotByDialKey("b-direct");
    ASSERT_EQ(direct.base.phase, pp::amp::PeerLinkPhase::Connected);
    ASSERT_NE(direct.transport, pp::amp::TransportClass::Carrier);
    direct_link_ = direct.handle;
  }

  /** One audio frame each way, as a live call sends. */
  void SendNext() {
    const auto sent = a_call_->SendAudio(leg_, {0x11, 0x22}, ++seq_, 0);
    if (!a_call_->PathState(leg_).reconnecting) { // no path to send on while reconnecting
      ASSERT_TRUE(static_cast<bool>(sent)) << sent.error().message;
    }
    (void)b_call_->SendAudio(b_call_->PrimaryLinkId(), {0x33}, seq_, 0);
  }

  /**
   * Pumps until `done` while `budget` of the harness's virtual clock passes, 5 ms a round: the leg's path timers
   * (heartbeats, silence, release, migrate / reconnect deadlines) and Amp's 50 ms housekeeping all run on that
   * clock, so the same rounds see the same timer firings on any machine.
   */
  bool PumpVirtualUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget) {
    constexpr int64_t kRoundMs = 5;
    for (int64_t passed = 0; !done() && passed < budget.count(); passed += kRoundMs) {
      harness_->PumpAll(); // advances the clock 1 ms
      harness_->clock->Advance(kRoundMs - 1);
    }
    return done();
  }

  /** The call under way a moment: each end has heard the other's heartbeats (silence on the path then means it died). */
  void HearEachOther() {
    PumpVirtualUntil([] { return false; }, std::chrono::milliseconds(2 * kLivePathActiveHeartbeatMs));
  }

  /** The relay goes silent until `reconnecting` holds (both ends: the path is lost, no other link). */
  void LoseTheRelayUntil(const std::function<bool()>& reconnecting) {
    harness_->io_r->SetDropRate(1.0);
    for (int i = 0; i < 60 && !reconnecting(); ++i) {
      harness_->clock->Advance(250);
      harness_->PumpAll();
    }
  }

  /** The offerer's pair policy says relay only. */
  bool relay_only_ = false;
  /** The answerer's pair policy says relay only (its answer to the offerer's hello says so). */
  bool answer_relay_only_ = false;
  /** Both ends' automatic move onto a direct link (the calls' default is on; these tests move the call themselves). */
  bool auto_upgrade_ = false;
  const std::string call_id_ = "call-k3-migrate";
  ByteVector key_ = ByteVector(32, 0x33);
  LiveLinkId leg_{};
  /** A redial's end; the fixture's, so a leg stopped at teardown still has it. */
  LinkCompletion redial_;
  pp::amp::LinkHandle direct_link_{};
  uint32_t seq_ = 0;
  std::mutex mu_;
  std::vector<uint32_t> b_seqs_;
  std::atomic<bool> a_connected_{false};
  std::atomic<bool> b_connected_{false};
  std::atomic<bool> a_failed_{false};
  std::atomic<bool> b_failed_{false};
  std::atomic<LiveLinkKind> a_path_{LiveLinkKind::Unknown};
  std::atomic<LiveLinkKind> b_path_{LiveLinkKind::Unknown};
  std::atomic<int> a_lost_{0};
  std::atomic<int> b_lost_{0};
  std::atomic<int> a_ended_{0};
  std::atomic<int> b_ended_{0};
  std::atomic<LiveTransportErr> a_fail_code_{LiveTransportErr::Ok};
  std::atomic<LiveTransportErr> b_fail_code_{LiveTransportErr::Ok};
};

TEST_F(LivePairOnPathsTest, MovesByKindTakeTheLinkOfThatKind) {
  LiveRelayedSessionWithDirectLink();
  const auto move = [&](const LiveLinkKind kind) {
    std::atomic<bool> done{false};
    Roe<void> result = Error("pending");
    a_call_->MigrateLinkToKind(leg_, kind, [&](Roe<void> r) {
      result = std::move(r);
      done.store(true, std::memory_order_release);
    });
    for (int i = 0; i < 400 && !done.load(std::memory_order_acquire); ++i) {
      SendNext();
      harness_->PumpAll();
    }
    EXPECT_TRUE(done.load(std::memory_order_acquire));
    return result;
  };
  const auto settled = [&] {
    return PumpVirtualUntil(
        [&] {
          SendNext();
          const LivePathState a = a_call_->PathState(leg_);
          const LivePathState b = b_call_->PathState(b_call_->PrimaryLinkId());
          return !a.candidate && !a.retiring && !b.candidate && !b.retiring;
        },
        std::chrono::seconds(4));
  };

  // Relayed → Direct: the direct link, both ends; the relay path the call left stays as its standby (K002).
  const Roe<void> to_direct = move(LiveLinkKind::Direct);
  ASSERT_TRUE(to_direct) << to_direct.error().message;
  ASSERT_TRUE(settled());
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Direct);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Direct);
  EXPECT_EQ(a_path_.load(), LiveLinkKind::Direct);
  EXPECT_EQ(b_path_.load(), LiveLinkKind::Direct);
  EXPECT_EQ(a_call_->PathState(leg_).standby_kind, LiveLinkKind::Relayed);

  // Direct again: the link the call rides — nothing to move, coded so.
  const Roe<void> again = move(LiveLinkKind::Direct);
  ASSERT_FALSE(again);
  EXPECT_EQ(again.error().code, static_cast<int32_t>(LiveTransportErr::AlreadyOnLink)) << again.error().message;

  // Direct → Relayed (TX-only escalation's move): onto the relayed link, never the direct one.
  const Roe<void> to_relay = move(LiveLinkKind::Relayed);
  ASSERT_TRUE(to_relay) << to_relay.error().message;
  ASSERT_TRUE(settled());
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_EQ(a_path_.load(), LiveLinkKind::Relayed);
  EXPECT_EQ(a_call_->PathState(leg_).active_gen, 2u);
  EXPECT_FALSE(a_failed_.load());
  EXPECT_FALSE(b_failed_.load());

  // Every frame A sent arrived at B once, in order, across both moves.
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu_);
        return b_seqs_.size() >= seq_;
      },
      2000);
  std::lock_guard lock(mu_);
  std::vector<uint32_t> expected(seq_);
  for (uint32_t i = 0; i < seq_; ++i) {
    expected[i] = i + 1;
  }
  EXPECT_EQ(b_seqs_, expected);
}

// k4: the relay dies under the call — the paths report it lost (Reconnecting…), the call keeps it for the window, and
// the offerer's re-anchor (a move by kind onto a new direct link) brings it back on both ends.
TEST_F(LivePairOnPathsTest, ACallWithNoPathLeftComesBackOnANewLink) {
  LiveRelayedSessionWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  LoseTheRelayUntil([&] {
    return a_call_->PathState(leg_).reconnecting && b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting;
  });
  ASSERT_TRUE(a_call_->PathState(leg_).reconnecting) << "the relay is gone: no path left";
  ASSERT_TRUE(b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady) << "kept for the reconnect window";
  EXPECT_FALSE(a_failed_.load());
  EXPECT_FALSE(b_failed_.load());
  harness_->PumpUntil([&] { return a_lost_.load() > 0 && b_lost_.load() > 0; }, 1000);
  EXPECT_EQ(a_lost_.load(), 1) << "the loss is the call's on_path_lost";
  EXPECT_EQ(b_lost_.load(), 1);

  ConnectDirectLink();
  std::atomic<bool> done{false};
  Roe<void> result = Error("pending");
  a_call_->MigrateLinkToKind(leg_, LiveLinkKind::Direct, [&](Roe<void> r) {
    result = std::move(r);
    done = true;
  });
  for (int i = 0; i < 400 && !(done.load() && !b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting); ++i) {
    SendNext();
    harness_->PumpAll();
  }
  ASSERT_TRUE(done.load());
  ASSERT_TRUE(result) << result.error().message;
  EXPECT_FALSE(a_call_->PathState(leg_).reconnecting);
  EXPECT_FALSE(b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting);
  EXPECT_EQ(a_path_.load(), LiveLinkKind::Direct) << "back: the call's on_path_changed";
  EXPECT_EQ(b_path_.load(), LiveLinkKind::Direct);
  const size_t before = [&] {
    std::lock_guard lock(mu_);
    return b_seqs_.size();
  }();
  SendNext();
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu_);
        return b_seqs_.size() > before;
      },
      2000);
  std::lock_guard lock(mu_);
  EXPECT_GT(b_seqs_.size(), before) << "media flows again";
  EXPECT_FALSE(a_failed_.load());
  EXPECT_FALSE(b_failed_.load());
}

// k4-3: a peer from before k4 tears its leg down when the path dies and redials with a fresh hello for the same call.
// The reconnecting end takes it instead of refusing it as busy (the session's rule; its set waits for no migration).
TEST_F(LivePairOnPathsTest, FreshHelloFromARedialingPeerReplacesAReconnectingSession) {
  LiveRelayedSessionWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  LoseTheRelayUntil([&] { return b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting; });
  ASSERT_TRUE(b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting);
  // The "older" offerer: tear down, then connect again over the direct link.
  a_call_->DetachLink(leg_);
  harness_->PumpAll();
  ConnectDirectLink();
  b_connected_ = false;
  LivePairConnectParams params;
  params.peer_key = "b-direct";
  params.session_id = call_id_;
  params.media_epoch = 1;
  params.media_key = key_;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;
  LinkCompletion redial;
  leg_ = a_call_->StartLink(params, {}, redial.Fn(), 8000);
  ASSERT_TRUE(leg_);
  redial.PumpUntilDone(*harness_);
  ASSERT_TRUE(redial.result) << redial.result.error().message;
  harness_->PumpUntil([&] { return b_connected_.load(); }, 2000);
  EXPECT_TRUE(b_connected_.load()) << "the redial was answered";
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_FALSE(b_call_->PathState(b_call_->PrimaryLinkId()).reconnecting);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Direct);
  EXPECT_FALSE(b_failed_.load());
}

// The same redial before this end noticed anything: the old path's close is still on the way (here the relay went
// silent and the redial took the direct link; with Amp v9 the close may also come after a hello on the same link). The
// fresh hello waits for the old path's end — then it is taken, the path lost first, as when the close came first —
// rather than being refused as busy at once.
TEST_F(LivePairOnPathsTest, FreshHelloBeforeTheOldPathsEndWaitsForItAndIsTaken) {
  RedialBeforeBNoticesTheOldPathsEnd(std::chrono::seconds(6));
}

// The hello waits as long as B's own paths take to lose a silent one: a host may be set to a longer silence.
TEST_F(LivePairOnPathsTest, AFreshHelloWaitsAsLongAsThePathsTakeToLoseTheOldOne) {
  b_call_ = MakeLegs(*harness_->runtime_b, {.active_silence_lost = std::chrono::seconds(6)});
  b_call_->Start();
  RedialBeforeBNoticesTheOldPathsEnd(std::chrono::seconds(9));
}

// k4-3, K014: no new path within the reconnect window (the calls' length, each set's) → the paths are gone, and the call
// reports a dropped call — never "connect timed out", never a clean end.
TEST_F(LivePairOnPathsTest, NoNewPathWithinTheWindowDropsTheCall) {
  a_call_->SetReconnectWindowForTest(std::chrono::milliseconds(300));
  b_call_->SetReconnectWindowForTest(std::chrono::milliseconds(300));
  LiveRelayedSessionWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  LoseTheRelayUntil([&] { return a_call_->PathState(leg_).reconnecting; });
  ASSERT_TRUE(a_call_->PathState(leg_).reconnecting);
  EXPECT_TRUE(PumpVirtualUntil([&] { return a_failed_.load() && b_failed_.load(); }, std::chrono::seconds(3)));
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
  EXPECT_EQ(a_fail_code_.load(), LiveTransportErr::Dropped);
  EXPECT_EQ(b_fail_code_.load(), LiveTransportErr::Dropped);
  EXPECT_EQ(a_ended_.load() + b_ended_.load(), 0);
}

// K014: hanging up says `bye` on the active path ahead of its close: the peer's leg ends as the call's end — no failure,
// no lost path, no reconnect window.
TEST_F(LivePairOnPathsTest, AHangUpSaysByeAndThePeersLegEndsCleanly) {
  LiveRelayedSessionWithDirectLink(/*with_direct=*/false);
  for (int i = 0; i < 5; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  a_call_->HangUpLink(leg_);
  harness_->PumpUntil([&] { return b_call_->Phase() == LivePairSessionPhase::Idle; }, 2000);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::Idle) << "the peer's leg is gone at once";
  EXPECT_EQ(b_ended_.load(), 1) << "reported as the peer ending the call";
  EXPECT_FALSE(b_failed_.load());
  EXPECT_EQ(b_lost_.load(), 0);
  EXPECT_FALSE(a_failed_.load()) << "our own hang-up reports nothing";
}

// A relay-only pair's call stays relayed whatever comes up — the offerer's set is opened relay-only
// (LivePairConnectParams::relay_only, from the pair policy), so neither the automatic upgrade nor a move by kind nor
// the peer's move takes the direct link, which LiveLinkCoordinator's quiet rebind could.
TEST_F(LivePairOnPathsTest, ARelayOnlyCallStaysOffTheDirectLink) {
  relay_only_ = true;
  auto_upgrade_ = true; // the calls' default: a relay-only set never upgrades
  LiveRelayedSessionWithDirectLink();
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(1500));
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed) << "no automatic upgrade";
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);

  // This end's move by kind reaches the relayed link only (the reach is exclude_direct): nothing to move.
  std::atomic<bool> moved{false};
  Roe<void> result = Error("pending");
  a_call_->MigrateLinkToKind(leg_, LiveLinkKind::Direct, [&](Roe<void> r) {
    result = std::move(r);
    moved = true;
  });
  harness_->PumpUntil([&] { return moved.load(); }, 1000);
  ASSERT_TRUE(moved.load());
  EXPECT_FALSE(result);
  // The peer's move onto the direct link: refused (migrate_ack no, relay only).
  std::atomic<bool> peer_moved{false};
  Roe<void> peer_result = Error("pending");
  b_call_->MigrateLinkToKind(b_call_->PrimaryLinkId(), LiveLinkKind::Direct, [&](Roe<void> r) {
    peer_result = std::move(r);
    peer_moved = true;
  });
  for (int i = 0; i < 400 && !peer_moved.load(); ++i) {
    SendNext();
    harness_->PumpAll();
  }
  ASSERT_TRUE(peer_moved.load());
  EXPECT_FALSE(peer_result);
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_FALSE(a_failed_.load());
  EXPECT_FALSE(b_failed_.load());
}

// Relay only on the answering end: B's own pair policy is relay only, A dialed with the default reach (it may use a
// direct link). B takes A's set relay-only at its answer, so a direct link coming up moves the call nowhere: B never
// upgrades, its own move by kind reaches only the relay, and A's moves onto the direct link — the automatic upgrade and
// an explicit one — are refused by B (migrate_ack no, relay only). The call stays on the relay at both ends.
TEST_F(LivePairOnPathsTest, ARelayOnlyAnswererKeepsTheCallOffTheDirectLinkWhateverTheOffererDialed) {
  answer_relay_only_ = true;
  auto_upgrade_ = true; // the calls' default on both ends: A's upgrade asks, B refuses
  LiveRelayedSessionWithDirectLink();
  ASSERT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(1500));
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed) << "A's automatic upgrade was refused";
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);

  // A, which dialed with the default reach, moves onto the direct link: B refuses it.
  std::atomic<bool> moved{false};
  Roe<void> result = Error("pending");
  a_call_->MigrateLinkToKind(leg_, LiveLinkKind::Direct, [&](Roe<void> r) {
    result = std::move(r);
    moved = true;
  });
  for (int i = 0; i < 400 && !moved.load(); ++i) {
    SendNext();
    harness_->PumpAll();
  }
  ASSERT_TRUE(moved.load());
  EXPECT_FALSE(result) << "the relay-only answerer refused the move onto the direct link";
  // B's own move by kind reaches the relayed link only (its set's reach is exclude_direct): nothing to move.
  std::atomic<bool> b_moved{false};
  Roe<void> b_result = Error("pending");
  b_call_->MigrateLinkToKind(b_call_->PrimaryLinkId(), LiveLinkKind::Direct, [&](Roe<void> r) {
    b_result = std::move(r);
    b_moved = true;
  });
  harness_->PumpUntil([&] { return b_moved.load(); }, 1000);
  ASSERT_TRUE(b_moved.load());
  EXPECT_FALSE(b_result);

  // Well past the upgrade's backoff: still on the relay at both ends, never a switch, and media flows.
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(12'000));
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Relayed);
  EXPECT_EQ(b_path_.load(), LiveLinkKind::Unknown) << "B's media never changed path";
  EXPECT_EQ(a_call_->PathState(leg_).active_gen, 0u);
  EXPECT_FALSE(a_failed_.load());
  EXPECT_FALSE(b_failed_.load());
  const size_t before = [&] {
    std::lock_guard lock(mu_);
    return b_seqs_.size();
  }();
  SendNext();
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu_);
        return b_seqs_.size() > before;
      },
      2000);
  std::lock_guard lock(mu_);
  EXPECT_GT(b_seqs_.size(), before);
}

TEST_F(AmpCircuitPairComposeTest, CircuitNestedEncryptedVideoOver16KiB) {
  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;

  const std::string session_id = "call-amp-circuit-video";
  ByteVector media_key(32, 0x42);

  std::mutex mu;
  bool answerer_connected = false;
  bool got_video = false;
  std::vector<uint8_t> received;
  uint8_t received_ch = 255;

  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] {
      std::lock_guard lock(mu);
      answerer_connected = true;
    };
    cbs.on_media = [&](uint8_t channel, const LiveFrameInfo&, const std::vector<uint8_t>& payload) {
      std::lock_guard lock(mu);
      received_ch = channel;
      received = payload;
      got_video = true;
    };
  }));

  LivePairConnectParams params;
  params.peer_key = harness_->peer_id_b;
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  std::atomic<bool> offerer_connected{false};
  LivePairCallbacks cbs;
  cbs.on_connected = [&] { offerer_connected.store(true, std::memory_order_release); };

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 8000);
  ASSERT_TRUE(leg_id);
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;

  harness_->PumpUntil([&] { return answerer_connected && offerer_connected.load(std::memory_order_acquire); }, 2500);
  ASSERT_TRUE(answerer_connected);
  ASSERT_TRUE(offerer_connected.load(std::memory_order_acquire));
  ASSERT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  ASSERT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);

  std::vector<uint8_t> video(20 * 1024, 0x7e);
  auto sent = a_call_->SendMedia(leg_id, 1, video, 1, 0);
  ASSERT_TRUE(sent) << sent.error().message;

  harness_->PumpUntil([&] { return got_video; }, 5000);
  ASSERT_TRUE(got_video) << "video frame not received; a_phase=" << static_cast<int>(a_call_->Phase())
                         << " b_phase=" << static_cast<int>(b_call_->Phase());
  EXPECT_EQ(received_ch, 1);
  EXPECT_EQ(received, video);

  a_call_->DetachLink(leg_id);
}

/** Double-NAT dogfood pattern: B holds Session to R before A StartBridge. */
TEST_F(AmpCircuitPairComposeTest, BridgeAfterAnswererWarmToRelay) {
  Wait<void> b_assoc;
  harness_->runtime_b->EnsureAssociation("relay", b_assoc.LinkFn());
  b_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(b_assoc.result) << b_assoc.result.error().message;
  ASSERT_TRUE(harness_->runtime_b->IsConnected("relay"));
  ASSERT_TRUE(!harness_->runtime_r->LinksOfPeer(harness_->peer_id_b).empty());

  Wait<void> a_assoc;
  harness_->runtime_a->EnsureAssociation("relay", a_assoc.LinkFn());
  a_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(a_assoc.result) << a_assoc.result.error().message;

  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;
  EXPECT_TRUE(harness_->runtime_a->IsConnected(harness_->peer_id_b));
}

/**
 * hard-w5 Phase-2 regression: dialer has a private punch-synced advertise MA for B.
 * Peer-id-only StartBridge must not send that MA to the hop (hop book stays SNAT/public).
 */
TEST_F(AmpCircuitPairComposeTest, PeerIdOnlyNestDoesNotPoisonRelayBookWithPrivateMa) {
  Wait<void> b_assoc;
  harness_->runtime_b->EnsureAssociation("relay", b_assoc.LinkFn());
  b_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(b_assoc.result) << b_assoc.result.error().message;
  ASSERT_TRUE(!harness_->runtime_r->LinksOfPeer(harness_->peer_id_b).empty());

  Wait<void> a_assoc;
  harness_->runtime_a->EnsureAssociation("relay", a_assoc.LinkFn());
  a_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(a_assoc.result) << a_assoc.result.error().message;

  const std::string private_ma = "/ip4/10.255.255.1/udp/9/adp/2/p2p/" + harness_->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_b, private_ma)));
  ASSERT_EQ(harness_->runtime_a->PreferredMultiaddr(harness_->peer_id_b).value_or(""), private_ma);

  const auto relay_ma_before = harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b);
  ASSERT_TRUE(relay_ma_before.has_value());
  EXPECT_EQ(*relay_ma_before, harness_->ma_b);

  auto nested = EstablishNestedPairPath(/*peer_id_only=*/true);
  ASSERT_TRUE(nested) << nested.error().message;
  EXPECT_TRUE(harness_->runtime_a->IsConnected(harness_->peer_id_b));

  const auto relay_ma_after = harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b);
  ASSERT_TRUE(relay_ma_after.has_value());
  EXPECT_EQ(*relay_ma_after, harness_->ma_b) << "hop book must stay dialable; private punch MA must not overwrite";
}

/**
 * Hop Preferred poisoned private while answerer still Connected: peer-id-only must splice the
 * live link (not dial the private MA into WaitAck timeout).
 */
TEST_F(AmpCircuitPairComposeTest, PeerIdOnlyPrefersConnectedOverStalePrivatePreferred) {
  Wait<void> b_assoc;
  harness_->runtime_b->EnsureAssociation("relay", b_assoc.LinkFn());
  b_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(b_assoc.result) << b_assoc.result.error().message;
  ASSERT_TRUE(!harness_->runtime_r->LinksOfPeer(harness_->peer_id_b).empty());

  Wait<void> a_assoc;
  harness_->runtime_a->EnsureAssociation("relay", a_assoc.LinkFn());
  a_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(a_assoc.result) << a_assoc.result.error().message;

  const std::string private_ma = "/ip4/10.255.255.1/udp/9/adp/2/p2p/" + harness_->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, private_ma)));
  ASSERT_EQ(harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b).value_or(""), private_ma);
  ASSERT_GT(ConnectedLinks(*harness_->runtime_r, harness_->peer_id_b), 0);

  auto nested = EstablishNestedPairPath(/*peer_id_only=*/true);
  ASSERT_TRUE(nested) << nested.error().message;
  EXPECT_TRUE(harness_->runtime_a->IsConnected(harness_->peer_id_b));
}

/**
 * Peer-id-only with private Preferred and no Connected answerer must not dial Preferred
 * (WaitAck hang). Hop may wait briefly for a far leg, then fail not-registered — still
 * well under a private-Preferred dial hang. Dogfood dual-NAT.
 */
TEST_F(AmpCircuitPairComposeTest, PeerIdOnlyPrivatePreferredFastFailsWhenNotConnected) {
  Wait<void> a_assoc;
  harness_->runtime_a->EnsureAssociation("relay", a_assoc.LinkFn());
  a_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(a_assoc.result) << a_assoc.result.error().message;

  // Do not park B. Poison hop book with a private Preferred for B.
  ASSERT_EQ(ConnectedLinks(*harness_->runtime_r, harness_->peer_id_b), 0u);
  const std::string private_ma = "/ip4/10.255.255.1/udp/9/adp/2/p2p/" + harness_->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, private_ma)));
  ASSERT_EQ(harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b).value_or(""), private_ma);

  mesh::CircuitBridgeTarget target;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
  ASSERT_TRUE(target.target_multiaddr.empty());

  // The hop answers 750 ms before the dialer's own deadline (kCircuitServeDialFarLegDeadlineSlackMs). On a loaded
  // machine that answer can come too late, and the dialer says "timed out": so a few tries, one of which it must reach.
  // A hop that dialled the private Preferred would answer none in time.
  std::string said;
  for (int i = 0; i < 5 && said.find("not registered") == std::string::npos; ++i) {
    Wait<mesh::CircuitTunnelBridgeResult> bridge_wait;
    // Short bridge budget so ServeDial far-leg wait caps quickly in this test.
    auto tunnel_id = circuit_a_->StartBridge("relay", target, {}, {}, bridge_wait.Fn(), 800);
    ASSERT_TRUE(static_cast<bool>(tunnel_id));
    // Harness PumpAll is a spin — sleep so ServeDial far-leg wait / tunnel deadline can elapse.
    harness_->PumpUntil(
        [&] {
          if (bridge_wait.done.load(std::memory_order_acquire)) {
            return true;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          return false;
        },
        2000);
    ASSERT_TRUE(bridge_wait.done.load(std::memory_order_acquire));
    ASSERT_FALSE(bridge_wait.result);
    said = bridge_wait.result.error().message;
  }
  EXPECT_NE(said.find("not registered"), std::string::npos) << said;
}

/**
 * Event-driven ServeDial: StartBridge while B is not Connected, then associate B→R —
 * PeerConnectedListener must resume the hop waiter (no wall-clock poll).
 */
TEST_F(AmpCircuitPairComposeTest, PeerIdOnlyServeDialResumesWhenFarLinkConnects) {
  Wait<void> a_assoc;
  harness_->runtime_a->EnsureAssociation("relay", a_assoc.LinkFn());
  a_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(a_assoc.result) << a_assoc.result.error().message;
  ASSERT_EQ(ConnectedLinks(*harness_->runtime_r, harness_->peer_id_b), 0u);

  mesh::CircuitBridgeTarget target;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;

  Wait<mesh::CircuitTunnelBridgeResult> bridge_wait;
  auto tunnel_id = circuit_a_->StartBridge("relay", target, {}, {}, bridge_wait.Fn(), 8000);
  ASSERT_TRUE(static_cast<bool>(tunnel_id));

  // Let dialer open circuit channel + hop arm ServeDial wait (must still be pending).
  for (int i = 0; i < 80 && !bridge_wait.done.load(std::memory_order_acquire); ++i) {
    harness_->PumpAll();
  }
  ASSERT_FALSE(bridge_wait.done.load(std::memory_order_acquire))
      << "ServeDial should wait for far leg, not fail immediately";

  Wait<void> b_assoc;
  harness_->runtime_b->EnsureAssociation("relay", b_assoc.LinkFn());
  b_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(b_assoc.result) << b_assoc.result.error().message;
  ASSERT_GT(ConnectedLinks(*harness_->runtime_r, harness_->peer_id_b), 0u);

  bridge_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(bridge_wait.result) << bridge_wait.result.error().message;
}

/**
 * Contrast: sending private target_multiaddr makes the hop RegisterEndpoint that MA
 * (book overwrite). Do not wait for dial timeout — only assert the poison write.
 */
TEST_F(AmpCircuitPairComposeTest, PrivateTargetMultiaddrPoisonsRelayBook) {
  Wait<void> a_assoc;
  harness_->runtime_a->EnsureAssociation("relay", a_assoc.LinkFn());
  a_assoc.PumpUntilDone(*harness_);
  ASSERT_TRUE(a_assoc.result) << a_assoc.result.error().message;

  const std::string private_ma = "/ip4/10.255.255.1/udp/9/adp/2/p2p/" + harness_->peer_id_b;
  ASSERT_EQ(harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b).value_or(""), harness_->ma_b);

  mesh::CircuitBridgeTarget target;
  target.target_peer_id = harness_->peer_id_b;
  target.target_multiaddr = private_ma;
  target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;

  Wait<mesh::CircuitTunnelBridgeResult> bridge_wait;
  auto tunnel_id = circuit_a_->StartBridge("relay", target, {}, {}, bridge_wait.Fn(), 500);
  ASSERT_TRUE(static_cast<bool>(tunnel_id));
  // Pump long enough for the hop to apply target_multiaddr RegisterEndpoint.
  harness_->PumpUntil(
      [&] {
        const auto ma = harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b);
        return ma && *ma == private_ma;
      },
      800);
  circuit_a_->CancelTunnel(tunnel_id);

  const auto relay_ma = harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b);
  ASSERT_TRUE(relay_ma.has_value());
  EXPECT_EQ(*relay_ma, private_ma) << "documents hop-book overwrite (hard-w5 poison mode)";
}

} // namespace
} // namespace pp::live
