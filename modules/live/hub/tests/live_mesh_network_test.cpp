// calls-through-live C2 (CT003): live's binding on the mesh (LiveMeshNetwork) — one per connectivity in every build, its
// two hooks shared by the products and undone at Close with none running after, a new binding for the next profile, a
// closed one that answers empty and tells no address, and the network change as the app passes it on.
#include "live/hub/LiveMeshNetwork.h"
#include "live/hub/LiveDevice.h"
#include "live/hub/LiveHost.h"
#include "live/testing/LiveTestMesh.h"
#include "live/testing/PairPathFakes.h"
#include "live/transport/LivePathsTransport.h"

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_harness_support.h"

#include "mesh/host/LocalNetworkChange.h"

#include "core/product/MeshConfig.h"
#include "core/types/NetworkChange.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using namespace std::chrono_literals;

/** The app's side: it keeps the connectivity's relay-chosen slot and passes each choice on, as it does (K015). */
class LiveMeshNetworkTest : public ::testing::Test {
protected:
  LiveMeshNetwork::Deps Deps() {
    LiveMeshNetwork::Deps deps = mesh_.Deps();
    deps.set_on_relay_chosen = [this](LiveMeshNetwork::RelayChosenFn hook) { on_relay_chosen_ = std::move(hook); };
    return deps;
  }
  std::unique_ptr<LiveMeshNetwork> Make() {
    auto made = LiveMeshNetwork::Make(Deps());
    EXPECT_TRUE(made) << made.error().message;
    return made ? std::move(*made) : nullptr;
  }
  /** The connectivity's owner hears a relay chosen: its own note, then who asked for it. */
  void RelayChosen(const std::string& relay) {
    owner_heard_.push_back(relay);
    if (on_relay_chosen_) {
      on_relay_chosen_(relay);
    }
  }

  live_testing::LiveTestMesh mesh_;
  LiveMeshNetwork::RelayChosenFn on_relay_chosen_;
  std::vector<std::string> owner_heard_;
};

TEST_F(LiveMeshNetworkTest, AMakeWithoutItsPartsIsRefused) {
  LiveMeshNetwork::Deps no_mesh = Deps();
  no_mesh.connectivity = nullptr;
  EXPECT_FALSE(LiveMeshNetwork::Make(std::move(no_mesh)));
  LiveMeshNetwork::Deps no_owner = Deps();
  no_owner.set_on_relay_chosen = {};
  EXPECT_FALSE(LiveMeshNetwork::Make(std::move(no_owner))) << "the slot is its owner's: never taken without asking";
  EXPECT_TRUE(LiveMeshNetwork::Make(Deps())) << "a refused make holds nothing";
}

TEST_F(LiveMeshNetworkTest, OneBindingPerConnectivityUntilItCloses) {
  auto first = Make();
  std::vector<std::string> heard;
  ASSERT_TRUE(first->Subscribe({.on_relay_chosen = [&](const std::string& relay) { heard.push_back(relay); }}));
  EXPECT_FALSE(LiveMeshNetwork::Make(Deps())) << "a second would take the first one's hooks";
  RelayChosen("relayA");
  EXPECT_EQ(heard, std::vector<std::string>{"relayA"}) << "a refused make leaves the hooks as they were";

  live_testing::LiveTestMesh other;
  EXPECT_TRUE(LiveMeshNetwork::Make(other.Deps())) << "another mesh is another binding";

  first->Close();
  auto second = Make(); // the next profile's
  ASSERT_TRUE(second);
  second.reset(); // a binding that goes without Close frees it too
  EXPECT_TRUE(LiveMeshNetwork::Make(Deps()));
}

TEST_F(LiveMeshNetworkTest, EachProductHearsTheRelayAndOneTakesThePunch) {
  auto network = Make();
  std::vector<std::string> calls;
  std::vector<std::string> broadcast;
  std::vector<std::string> punched;
  const auto calls_id = network->Subscribe(
      {.on_relay_chosen = [&](const std::string& relay) { calls.push_back(relay); },
       .on_punch_request =
           [&](const std::string& target, const std::vector<std::string>& addrs, std::function<void(Roe<void>)> done) {
             punched.push_back(target + " " + addrs.front());
             done({});
           }});
  ASSERT_TRUE(calls_id);
  ASSERT_TRUE(network->Subscribe({.on_relay_chosen = [&](const std::string& relay) { broadcast.push_back(relay); }}));
  EXPECT_FALSE(network->Subscribe({.on_punch_request = [](const auto&, const auto&, auto) {}}))
      << "a punch request has one answer";

  RelayChosen("relayA");
  std::optional<Roe<void>> answered;
  const auto hook = network->PunchHookForTest();
  hook("peerB", {"addr"}, [&](Roe<void> r) { answered = std::move(r); });
  EXPECT_EQ(punched, std::vector<std::string>{"peerB addr"});
  ASSERT_TRUE(answered);
  EXPECT_TRUE(*answered);

  network->Unsubscribe(*calls_id);
  RelayChosen("relayB");
  EXPECT_EQ(calls, std::vector<std::string>{"relayA"});
  EXPECT_EQ(broadcast, (std::vector<std::string>{"relayA", "relayB"}));
  answered.reset();
  hook("peerB", {"addr"}, [&](Roe<void> r) { answered = std::move(r); });
  ASSERT_TRUE(answered) << "answered with nobody to ask: the reach waits for it";
  EXPECT_FALSE(*answered);
}

TEST_F(LiveMeshNetworkTest, AfterCloseNoHookReachesAProductAndTheOwnersOwnStays) {
  auto network = Make();
  int heard = 0;
  ASSERT_TRUE(network->Subscribe({.on_relay_chosen = [&](const std::string&) { ++heard; },
                                  .on_punch_request = [&](const auto&, const auto&, auto) { ++heard; },
                                  .on_network_change = [&](const LiveNetworkChange&) { ++heard; }}));
  // Hooks the mesh had taken when the binding closed: they run after it is gone.
  const LiveMeshNetwork::RelayChosenFn late_relay = on_relay_chosen_;
  const auto late_punch = network->PunchHookForTest();
  network->Close();
  EXPECT_FALSE(on_relay_chosen_) << "undone through the owner's function";
  EXPECT_FALSE(network->IsOpen());
  EXPECT_FALSE(network->Subscribe({}));
  network->OnLocalNetworkChanged(NetworkState{}, nullptr);
  network->Close(); // again: nothing
  network.reset();

  late_relay("relayA");
  std::optional<Roe<void>> answered;
  late_punch("peerB", {}, [&](Roe<void> r) { answered = std::move(r); });
  RelayChosen("relayB");
  EXPECT_EQ(heard, 0);
  ASSERT_TRUE(answered);
  EXPECT_FALSE(*answered);
  EXPECT_EQ(owner_heard_, std::vector<std::string>{"relayB"});
}

TEST_F(LiveMeshNetworkTest, CloseWaitsForAHookAlreadyInAProduct) {
  auto network = Make();
  std::promise<void> inside;
  std::promise<void> let_go;
  std::atomic<bool> left{false};
  ASSERT_TRUE(network->Subscribe({.on_relay_chosen = [&](const std::string&) {
    inside.set_value();
    let_go.get_future().wait();
    left = true;
  }}));
  std::thread lane([hook = on_relay_chosen_] { hook("relayA"); });
  inside.get_future().wait();
  std::atomic<bool> closed{false};
  bool left_before_closed = false;
  std::thread owner([&] {
    network->Close();
    left_before_closed = left;
    closed = true;
  });
  EXPECT_FALSE(closed) << "the hook is still in the product";
  let_go.set_value();
  owner.join();
  lane.join();
  EXPECT_TRUE(left_before_closed) << "what the hook uses may go once Close returned";
}

TEST_F(LiveMeshNetworkTest, AClosedBindingAnswersEmptyAndRefuses) {
  live_testing::FakePairDial dial;
  LiveDevice device;
  LiveHost host{LiveHost::Deps{}};
  auto network = Make();
  network->BindTestPath(&dial, nullptr);
  EXPECT_TRUE(network->PairReach().IsUsable());
  const LiveReachSignaling::NetworkPorts ports = network->ReachPorts();
  EXPECT_TRUE(network->MayReachDirectly("account:anyone").allowed) << "no gate: anyone";
  EXPECT_TRUE(network->KnowsContact("account:anyone")) << "no gate: nothing to judge by";

  network->Close();
  EXPECT_FALSE(network->PairReach().IsUsable());
  EXPECT_EQ(network->HopRelay(device).relay, nullptr);
  EXPECT_FALSE(network->MakePairTransport());
  EXPECT_FALSE(host.StartTransport(*network));
  EXPECT_FALSE(network->MayReachDirectly("account:anyone").allowed) << "fail closed: our address is not told";
  EXPECT_FALSE(network->KnowsContact("account:anyone"));
  EXPECT_TRUE(network->LocalListenAddrs().empty());
  EXPECT_TRUE(network->LocalPeerId().empty());
  EXPECT_TRUE(network->ParkedRelays().empty());
  EXPECT_FALSE(network->ServesMediaRelay());
  network->WarmSeeds();
  network->ReserveOnSeeds();
  network->RegisterPeerListen("account:peer", {"/ip4/203.0.113.1/udp/1/adp/2"});
  network->AbortCircuitRequests();
  network->DetachRelayClient();
  std::optional<bool> parked;
  network->AwaitSeedParked(1'000, [&](bool ok) { parked = ok; });
  EXPECT_EQ(parked, false);
  std::optional<Roe<void>> burst;
  ports.punch_burst({"addr"}, 100, [&](Roe<void> r) { burst = std::move(r); }); // lent before the close
  ASSERT_TRUE(burst);
  EXPECT_FALSE(*burst);
  EXPECT_TRUE(ports.local_punch_addrs().empty());
}

TEST_F(LiveMeshNetworkTest, TheDisclosureGateSaysWhoMayLearnOurAddress) {
  mesh::AddressDisclosureGate gate;
  mesh::AddressDisclosurePolicy policy;
  policy.audience = mesh::DirectAudience::Contacts;
  policy.contacts = {"account:friend"};
  gate.Publish(policy);
  LiveMeshNetwork::Deps deps = Deps();
  deps.address_disclosure = &gate;
  auto network = LiveMeshNetwork::Make(std::move(deps));
  ASSERT_TRUE(network);
  const LiveDirectAnswer contact = (*network)->MayReachDirectly("account:friend");
  EXPECT_TRUE(contact.allowed);
  EXPECT_TRUE(contact.gated);
  EXPECT_EQ(contact.contacts, 1u);
  EXPECT_FALSE((*network)->MayReachDirectly("account:stranger").allowed);
  EXPECT_FALSE((*network)->MayReachDirectly(std::nullopt).allowed) << "not known yet, and not anyone may";
  EXPECT_TRUE((*network)->KnowsContact("account:friend"));
  EXPECT_FALSE((*network)->KnowsContact("account:stranger"));

  policy.audience = mesh::DirectAudience::Everyone;
  gate.Publish(policy);
  EXPECT_TRUE((*network)->MayReachDirectly(std::nullopt).allowed) << "read at each ask";
}

TEST_F(LiveMeshNetworkTest, ANetworkChangeReachesEachProductOnceAsTheMeshDecidedIt) {
  auto network = Make();
  std::vector<LiveNetworkChange> first;
  std::vector<LiveNetworkChange> second;
  ASSERT_TRUE(network->Subscribe({.on_network_change = [&](const LiveNetworkChange& c) { first.push_back(c); }}));
  ASSERT_TRUE(network->Subscribe({.on_network_change = [&](const LiveNetworkChange& c) { second.push_back(c); }}));
  NetworkState cellular;
  cellular.online = true;
  cellular.transport = NetworkTransport::Cellular;
  cellular.expensive = true;

  mesh::LocalNetworkChange mesh_change;
  mesh_change.was_online = true;
  mesh_change.online = true;
  mesh_change.attachment_changed = true;
  network->OnLocalNetworkChanged(cellular, &mesh_change);
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(second.size(), 1u);
  EXPECT_TRUE(first[0].attachment.online);
  EXPECT_TRUE(first[0].attachment.cellular);
  EXPECT_TRUE(first[0].attachment.expensive);
  EXPECT_TRUE(first[0].changed);
  EXPECT_EQ(first[0].moved, mesh::DecideLocalNetworkReaction(mesh_change).probe_links);
  EXPECT_TRUE(first[0].moved);

  network->OnLocalNetworkChanged(cellular, nullptr); // the mesh is not running: only the attachment is news
  ASSERT_EQ(first.size(), 2u);
  EXPECT_TRUE(first[1].attachment.cellular);
  EXPECT_FALSE(first[1].changed);
  EXPECT_FALSE(first[1].moved);
}

// A watch may report before a product is built (its first state comes once): who subscribes later is told what holds now.
TEST_F(LiveMeshNetworkTest, AProductThatComesLaterHearsWhatTheDeviceIsAttachedTo) {
  NetworkState wifi;
  wifi.online = true;
  wifi.transport = NetworkTransport::Wifi;
  NetworkState cellular = wifi;
  cellular.transport = NetworkTransport::Cellular;
  mesh::LocalNetworkChange moved;
  moved.was_online = true;
  moved.online = true;
  moved.attachment_changed = true;

  auto network = Make();
  std::vector<LiveNetworkChange> early;
  ASSERT_TRUE(network->Subscribe({.on_network_change = [&](const LiveNetworkChange& c) { early.push_back(c); }}));
  EXPECT_TRUE(early.empty()) << "not told yet: nothing is guessed";
  network->OnLocalNetworkChanged(wifi, nullptr);
  network->OnLocalNetworkChanged(cellular, &moved);
  EXPECT_EQ(early.size(), 2u);

  std::vector<LiveNetworkChange> late;
  ASSERT_TRUE(network->Subscribe({.on_network_change = [&](const LiveNetworkChange& c) { late.push_back(c); }}));
  ASSERT_EQ(late.size(), 1u) << "the last one only";
  EXPECT_TRUE(late[0].attachment.cellular);
  EXPECT_FALSE(late[0].changed) << "no change for a product that had no paths then: no churn, no re-dial";
  EXPECT_FALSE(late[0].moved);
  EXPECT_EQ(early.size(), 2u) << "nobody else hears it again";
  EXPECT_TRUE(network->Subscribe({})) << "a product that takes no network news";

  network->Close();
  network = Make(); // the next profile's: it was told nothing
  std::vector<LiveNetworkChange> next;
  ASSERT_TRUE(network->Subscribe({.on_network_change = [&](const LiveNetworkChange& c) { next.push_back(c); }}));
  EXPECT_TRUE(next.empty());
}

TEST_F(LiveMeshNetworkTest, ARelayIsWhoSaidSoOrWhoTheDirectoryLists) {
  LiveMeshNetwork::Deps deps = Deps();
  const auto row = [](const std::string& peer, const bool relay) {
    mesh::MeshDirectoryNode node;
    node.peer_id = peer;
    node.media_relay = relay;
    return node;
  };
  deps.list_directory_nodes = [row] {
    return std::vector<mesh::MeshDirectoryNode>{row("listed", true), row("no", false)};
  };
  deps.list_dht_nodes = [row] { return std::vector<mesh::MeshDirectoryNode>{row("found", true)}; };
  deps.mesh_config = [] {
    MeshConfig config;
    config.trusted_relays_only = true;
    return std::make_shared<const MeshConfig>(config);
  };
  auto network = LiveMeshNetwork::Make(std::move(deps));
  ASSERT_TRUE(network);
  LiveDevice device;
  const LiveHopRelayDeps hops = (*network)->HopRelay(device);
  EXPECT_TRUE(hops.trusted_relays_only);
  EXPECT_TRUE(hops.peer_has_media_relay("listed"));
  EXPECT_TRUE(hops.peer_has_media_relay("found"));
  EXPECT_FALSE(hops.peer_has_media_relay("no"));
  EXPECT_FALSE(hops.peer_has_media_relay("said"));
  (void)device.NotePeerCaps("said", LivePeerCaps{true}); // an invite or an answer said so
  EXPECT_TRUE(hops.peer_has_media_relay("said"));
  EXPECT_EQ(hops.list_media_relay_peers().size(), 3u);
}

/** A running mesh of one device, on a network in memory. */
class LiveMeshNetworkOnAHostTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    mesh::MeshConnectivityDeps wiring;
    wiring.mesh = [this] { return &host_; };
    mesh_.connectivity.SetDeps(std::move(wiring));
    auto keys = pp::crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(keys);
    auto id = pp::crypto::PeerIdFromMlDsaPublicKey(keys->public_key);
    ASSERT_TRUE(id);
    const pp::adp::IpEndpoint at = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
    pp::amp::AmpStack::Config config;
    config.identity.ml_dsa_secret_key = std::move(keys->secret_key);
    config.identity.ml_dsa_public_key = std::move(keys->public_key);
    config.local_peer_id = *id;
    config.link_config = mesh::test::AmpMeshTestLinkConfig();
    auto stack =
        pp::amp::AmpStack::Create(std::make_shared<pp::adp::MemoryDatagramIo>(net_, at), clock_, std::move(config));
    ASSERT_TRUE(stack);
    auto listen = pp::amp::FormatAdpMultiaddr(at, *id);
    ASSERT_TRUE(listen);
    ASSERT_TRUE(mesh::test::AttachAmpStack(host_, std::move(*stack), *listen).isOk());
    mesh_.connectivity.Wire();
  }
  void TearDown() override {
    mesh_.connectivity.InvalidateAsyncOps();
    host_.Stop();
    mesh_.connectivity.ResetAfterMeshStop();
    mesh_.connectivity.Clear();
  }

  /** The timers a pair's paths run on when the host's settings name these. */
  LivePathTimers TimersWith(const core::PathTimers& set) {
    auto config = std::make_shared<MeshConfig>();
    config->path_timers = set;
    LiveMeshNetwork::Deps deps = mesh_.Deps();
    deps.host = [this] { return &host_; };
    deps.mesh_config = [config] { return config; };
    auto network = LiveMeshNetwork::Make(std::move(deps));
    EXPECT_TRUE(network);
    auto transport = (*network)->MakePairTransport();
    EXPECT_TRUE(transport);
    return transport ? transport->Legs().PathsForTest()->Timers() : LivePathTimers{};
  }

  std::shared_ptr<pp::adp::VirtualClock> clock_ = std::make_shared<pp::adp::VirtualClock>();
  std::shared_ptr<pp::adp::MemoryDatagramHub> net_ = std::make_shared<pp::adp::MemoryDatagramHub>();
  mesh::MeshHost host_{mesh::MeshExecutors{}, MetricsRegistry::Global()};
  live_testing::LiveTestMesh mesh_;
};

// The redial's hold, the failover and the heartbeats read these from the paths: a time the host's settings name must
// arrive there (they come from its config file, which core's MeshConfigFromObject reads).
TEST_F(LiveMeshNetworkOnAHostTest, ATimerInTheHostsSettingsReachesThePairsPaths) {
  EXPECT_EQ(TimersWith({.active_heartbeat = 250ms,
                        .standby_heartbeat = 7000ms,
                        .active_silence_failover = 1250ms,
                        .active_silence_lost = 4500ms,
                        .migrate_timeout = 6500ms}),
            (LivePathTimers{.active_heartbeat = 250ms,
                            .standby_heartbeat = 7000ms,
                            .active_silence_failover = 1250ms,
                            .active_silence_lost = 4500ms,
                            .migrate_timeout = 6500ms}));
  EXPECT_EQ(TimersWith({.active_silence_lost = 4500ms}), (LivePathTimers{.active_silence_lost = 4500ms}))
      << "the rest are live's own";
  EXPECT_EQ(TimersWith({}), LivePathTimers{});
}

} // namespace
} // namespace pp::live
