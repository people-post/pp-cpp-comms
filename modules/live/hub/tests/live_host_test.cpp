// Live's host (live-products LP001): what a product builds once per device — the engine lent or none, the device's live
// side, the pair transport and the doorway's routing by namespace — and a product's sessions on it, without calls.

#include "live/hub/LiveHost.h"
#include "live/hub/LiveRelayPath.h"
#include "live/hub/LiveSession.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeLiveSignals.h"
#include "live/testing/LiveSim.h"
#include "live/testing/LoopbackOutbox.h"
#include "live/testing/OnOwner.h"
#include "live/testing/PairPathFakes.h"
#include "live/testing/SimNet.h"
#include "live/testing/SimPair.h"
#include "live/testing/SimRelay.h"
#include "live/types/MediaRelayStream.h"
#include "live/types/MediaSessionsOwner.h"
#include "common/runtime/AppRuntime.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/runtime/OwnerTasks.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live::live_testing {
namespace {

// --- The doorway's routing -----------------------------------------------------------------------------------------

/** One product's answers: open sessions, a key, and who it accepted. */
struct ProductAnswers {
  int accepted = 0;
  LiveInboundPorts Ports() {
    LiveInboundPorts ports;
    ports.session_open = [](const std::string&) { return true; };
    ports.load_key = [](const std::string&, uint32_t) -> std::optional<ByteVector> { return ByteVector(32, 0x22); };
    ports.on_accepted = [this](const LiveInboundHello&) {
      ++accepted;
      LivePairCallbacks callbacks;
      callbacks.on_connected = []() {};
      return callbacks;
    };
    return ports;
  }
};

class LiveHostDoorwayTest : public ::testing::Test {
protected:
  void SetUp() override {
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();
    host_ = std::make_unique<LiveHost>(LiveHost::Deps{});
    host_->UseDevice(nullptr);
    LiveDevice& device = host_->Device();
    events_ = std::make_unique<LoopbackOutbox<DoorwayEvent>>([&device](DoorwayEvent& event) {
      if (LiveDoorway* doorway = device.Doorway()) {
        doorway->Handle(event);
      }
    });
    (void)host_->BuildDoorway(transport_, events_->Get());
  }
  void TearDown() override {
    OnMediaSessionsOwner([&] { host_->Device().Doorway()->Shutdown(); });
    AppRuntime::Shutdown();
    host_.reset();
    events_.reset();
    AppRuntime::ShutdownUI();
  }

  /** A hello for `session_id`: whether the doorway answered it with a key (accepted). */
  bool Hello(const std::string& session_id) {
    LivePairConnectParams params;
    params.session_id = session_id;
    params.media_epoch = 1;
    params.peer_key = "12D3KooWPeer";
    params.offerer = true;
    LivePairCallbacks callbacks;
    EXPECT_TRUE(transport_.DeliverHello(params, callbacks));
    return !params.media_key.empty();
  }

  FakePairTransport transport_;
  std::unique_ptr<LiveHost> host_;
  std::unique_ptr<LoopbackOutbox<DoorwayEvent>> events_;
};

TEST_F(LiveHostDoorwayTest, AHelloGoesToTheProductWhoseNamespaceNamesItsSession) {
  ProductAnswers calls;
  ProductAnswers game;
  ASSERT_TRUE(OnMediaSessionsOwner([&] { return static_cast<bool>(host_->Register("call:", calls.Ports())); }));
  ASSERT_TRUE(OnMediaSessionsOwner([&] { return static_cast<bool>(host_->Register("game:", game.Ports())); }));
  EXPECT_TRUE(Hello("call:1"));
  EXPECT_TRUE(Hello("game:7"));
  EXPECT_EQ(calls.accepted, 1);
  EXPECT_EQ(game.accepted, 1);
  EXPECT_FALSE(Hello("other:1")) << "no product's namespace: refused, as a session not open";
  EXPECT_EQ(calls.accepted + game.accepted, 2);
}

TEST_F(LiveHostDoorwayTest, ANamespaceIsOneProductsAndAnUnregisteredOneIsRefused) {
  ProductAnswers calls;
  OnMediaSessionsOwner([&] {
    ASSERT_TRUE(host_->Register("call:", calls.Ports()));
    EXPECT_FALSE(host_->Register("call:", calls.Ports())) << "registered already";
    EXPECT_FALSE(host_->Register("call:x", calls.Ports())) << "inside a registered namespace";
    EXPECT_FALSE(host_->Register("ca", calls.Ports())) << "around a registered namespace";
    EXPECT_FALSE(host_->Register("", calls.Ports())) << "no namespace";
  });
  EXPECT_TRUE(Hello("call:1"));
  OnMediaSessionsOwner([&] { host_->Unregister("call:"); });
  EXPECT_FALSE(Hello("call:2")) << "the product let go: its sessions are no longer answered";
}

// --- A data-only product's sessions ---------------------------------------------------------------------------------

/**
 * What a product lends a relay path, as the test plays it: the session's key, a seat request in its role, and its
 * own publisher stream (its participant id's).
 */
class ProductRelayHost final : public ILiveRelayPathHost {
public:
  ProductRelayHost(std::string session, std::string self, IMediaSessionEngine& engine)
      : session_(std::move(session)), self_(std::move(self)), engine_(engine) {}
  Roe<void> LoadKey(LiveSeatAttach& at) override {
    at.epoch = 1;
    at.key = ByteVector(32, 0x33); // the session's key, which every member got with the session
    return {};
  }
  mesh::MediaRelayAttachRequest SeatRequest(const LiveSeatNotice& target) override {
    return LiveRelaySeat::Request(LiveRole::PublisherAndSubscriber, session_, 3, 32'000, 64'000, target.relay_peer_id,
                                  target.relay_addr);
  }
  std::string RelayAddr(const std::string&) override { return {}; }
  bool MayHostSeats() override { return false; }
  int64_t OwnRelayUpBps() override { return 0; }
  uint32_t LocalStream() override { return PublisherStreamIdForIdentity(self_); }
  void OnSeatAnswered(const LiveSeatAttach&, int64_t) override {}
  Roe<void> Admits(const LiveSeatAttach&) override { return {}; }
  bool HoldsMedia() override { return true; }
  Roe<void> StartEngine(MediaPacketSendFn send) override { return engine_.StartDuplex(session_, std::move(send)); }
  void StopEngine(const char*) override { engine_.Stop(); }
  bool SessionActive() override { return true; }
  void RefreshAdaptation() override {}
  /** The seat carries: the product steps the session's path (calls does it in its group path until live-products P4). */
  void OnSeatLive(const LiveSeatAttach&, bool) override {
    LivePathFacts facts;
    facts.by = LivePathKind::RelaySeat;
    facts.media_live = true;
    (void)session->StepPath(LivePathEvent::Seated, facts);
  }
  LiveSession* session = nullptr;
  void OnReattaching(int) override {}
  void OnReattached() override {}
  void OnReattachSlow() override {}
  void InstallCurrentKey() override {}
  Error Failure(LiveErrorCode code) override { return Error(LiveErrorCodeName(code)); }

private:
  const std::string session_;
  const std::string self_;
  IMediaSessionEngine& engine_;
};

constexpr const char* kSession = "game:table-1";
constexpr const char* kRelay = "peerRelay";
constexpr const char* kRelayAddr = "/ip4/1.2.3.4/udp/443/p2p/peerRelay";

/** One member's device: a host with no media engine, the product's session on it, its seat on the shared relay. */
struct Member {
  Member(LiveSim& sim, SimNet& net, SimRelays& relays, const std::string& name, const std::string& other)
      : id(name),
        tasks(sim.Owner()),
        client(net, relays, name),
        dial(net, name),
        session(kSession, (host.UseDevice(nullptr), host.SessionEngine()), policy),
        relay_host(kSession, name, host.SessionEngine()) {
    host.Device().SetRelay(mesh::MediaRelayAttachPorts{.relay = &client, .dial = &dial});
    OwnerOutbox<LiveEvent>::Sink sink;
    sink.emit = [this](const LiveEvent& event) {
      if (const auto* message = std::get_if<live_event::DataMessage>(&event)) {
        got.push_back(std::string(message->message.message.begin(), message->message.message.end()));
      }
    };
    sink.after = [](std::chrono::milliseconds, const LiveEvent&) { return OwnerExecutor::TimerId{0}; };
    sink.cancel = [](OwnerExecutor::TimerId) {};
    session.SetOutbox(OwnerOutbox<LiveEvent>(std::move(sink)));
    session.SetDataClock(&sim.Clock());
    session.Admit(other, LiveRole::PublisherAndSubscriber);
    session.EnableDataChannel(2);
    // The session's key, which every member got with the session (keys are the product's until live-products P3).
    session.Keys()->Install(1, ByteVector(32, 0x33), sim.Clock().NowMs());
    LiveRelayPathSpec spec;
    spec.frame_context = std::string("game-frames|") + kSession;
    spec.send = host.Device().Relay()->send;
    spec.seat_ports = [device = &host.Device()]() { return device->Relay()->ports; };
    spec.signals = &signals;
    spec.clock = &sim.Clock();
    LiveRelayPath& path = session.OpenRelayPath(std::move(spec));
    relay_host.session = &session;
    path.SetHost(&relay_host);
    LiveRelayPathPorts ports;
    ports.self = [name]() { return std::optional<LiveParticipantId>(name); };
    path.SetPorts(std::move(ports));
    path.SetOutbox(MakeOwnerOutbox<LiveRelayPathEvent>(tasks, [](LiveRelayPathEvent&) {}));
    session.RelaySeat()->SetOutbox(MakeOwnerOutbox<LiveRelaySeatEvent>(tasks, [this](LiveRelaySeatEvent& event) {
      if (auto* attached = std::get_if<live_seat_event::Attached>(&event)) {
        session.RelaySeat()->OnAttached(*attached);
      }
    }));
  }
  ~Member() { session.CloseRelayPath(); }

  std::string id;
  pp::OwnerTasks tasks;
  SimRelayClient client;
  SimDial dial;
  LiveHost host{LiveHost::Deps{}}; // a data-only product: no media engine lent
  FakeLivePolicy policy;
  FakeLiveSignals signals;
  LiveSession session;
  ProductRelayHost relay_host;
  std::vector<std::string> got;
};

class LiveHostSessionTest : public ::testing::Test {
protected:
  void SetUp() override {
    net_.AddEndpoint("relay", kRelay, "1.2.3.4");
    for (const auto& [name, ip] : {std::pair{"A", "10.0.0.1"}, std::pair{"B", "10.0.0.2"}}) {
      net_.AddEndpoint(name, std::string("peer") + name, ip);
      net_.Connect(name, "relay", SimLinkSpec{25, 0, 0});
    }
    relays_.Add(relay_);
    a_ = std::make_unique<Member>(sim_, net_, relays_, "A", "B");
    b_ = std::make_unique<Member>(sim_, net_, relays_, "B", "A");
  }
  void TearDown() override {
    a_.reset();
    b_.reset();
    relays_.Remove(relay_);
  }

  void Seat(Member& member) {
    LiveSeatAttach at;
    at.target = LiveSeatNotice{kRelay, kRelayAddr, 0};
    at.epoch = 1;
    at.key = ByteVector(32, 0x33);
    std::optional<Roe<void>> seated;
    member.session.TakeSeat(std::move(at), [&seated](Roe<void> r) { seated = std::move(r); });
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return seated.has_value(); }, 20'000)) << sim_.Trace().Text();
    ASSERT_TRUE(*seated) << seated->error().message;
  }

  LiveSim sim_{31};
  SimNet net_{sim_};
  SimRelays relays_;
  SimRelay relay_{net_, SimRelaySpec{"relay", 4}};
  std::unique_ptr<Member> a_;
  std::unique_ptr<Member> b_;
};

// LP001: a product outside calls builds a host with no media engine, makes its sessions on it, takes a seat on a relay
// and exchanges data on a channel. No engine captures or plays anything.
TEST_F(LiveHostSessionTest, ADataOnlyProductsMembersExchangeDataThroughTheirSeats) {
  EXPECT_FALSE(a_->host.HasMedia());
  Seat(*a_);
  Seat(*b_);
  const std::string hello = "move e2e4";
  const Roe<void> sent = a_->session.SendData(
      2, 2'000, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(hello.data()), hello.size()));
  ASSERT_TRUE(sent) << sent.error().message;
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return !b_->got.empty(); }, 5'000)) << sim_.Trace().Text();
  EXPECT_EQ(b_->got.front(), hello);
  const MediaEngineHealth health = a_->host.SessionEngine().HealthSnapshot();
  EXPECT_EQ(health.tx_audio_frames, 0u) << "nothing captured";
  EXPECT_FALSE(a_->host.SessionEngine().HasLocalCapture());
}

} // namespace
} // namespace pp::live::live_testing
