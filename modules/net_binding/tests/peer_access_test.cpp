// Reaching peers directly (PeerAccess): the transports serve their ports on the node and stop serving them, a key is
// resolved to the PeerIds a port opens by (an account's devices: its kept card's, or with no card the ones named for
// it), where peers listen reaches the dial book under the PeerId each address names (ranked, undialable hosts dropped,
// ADP lists at once; a contact's for the devices proven its account's), the disclosure gate says how each PeerId may be reached, and warming marks and dials the
// resolved PeerIds.
#include "net_binding/PeerAccess.h"

#include "net_binding/AmpAccountCardTransport.h"
#include "net_binding/AmpDirectChatTransport.h"
#include "core/people/ContactTypes.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

using Addrs = std::vector<std::string>;

/** What a node's ports were asked: the ports made, the protocols served, the warm marks and the prefetches. */
struct Record {
  std::vector<std::pair<std::string, pp::amp::ChannelPolicy>> made;
  std::set<std::string> served;
  std::vector<std::string> warmed;
  std::vector<std::string> cleared;
  std::vector<std::string> prefetched;
  std::vector<std::string> tried_now;
};

/** A port that records; its node's reads and registrations are a real runtime's (the harness's A). */
class RecordingPort final : public PeerPort {
public:
  RecordingPort(std::string protocol_id, pp::amp::AmpRuntime& runtime, Record& record)
      : protocol_id_(std::move(protocol_id)), runtime_(runtime), record_(record) {}
  const std::string& ProtocolId() const override { return protocol_id_; }
  bool Serve(pp::amp::ProtocolPort::Inbound) override { return record_.served.insert(protocol_id_).second; }
  void StopServing() override { record_.served.erase(protocol_id_); }
  void Open(const std::string&, PeerReach, std::chrono::milliseconds, pp::amp::PortHandlers,
            mesh::MeshPortOpenCb) override {}
  void Warm(const std::string& peer_id) override { record_.warmed.push_back(peer_id); }
  void ClearWarm(const std::string& peer_id) override { record_.cleared.push_back(peer_id); }
  std::optional<pp::amp::AmpGuest> Guest() const override { return runtime_.Guest(); }

private:
  std::string protocol_id_;
  pp::amp::AmpRuntime& runtime_;
  Record& record_;
};

class RecordingPorts final : public PeerPorts {
public:
  explicit RecordingPorts(pp::amp::AmpRuntime& runtime) : runtime_(runtime) {}
  std::shared_ptr<PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) override {
    record.made.emplace_back(protocol_id, policy);
    return std::make_shared<RecordingPort>(protocol_id, runtime_, record);
  }
  std::optional<pp::amp::AmpGuest> Guest() const override { return runtime_.Guest(); }
  void Prefetch(const std::string& peer_id) override { record.prefetched.push_back(peer_id); }
  void TryNow(const std::string& peer_id) override { record.tried_now.push_back(peer_id); }

  Record record;

private:
  pp::amp::AmpRuntime& runtime_;
};

/** A policy as the wire sees it (the class, the message limit) and as the channel keeps it locally. */
void ExpectPolicy(const pp::amp::ChannelPolicy& got, const pp::amp::ChannelClass cls, const bool read_once,
                  const size_t max_message_bytes, const std::chrono::milliseconds read_timeout,
                  const pp::amp::KeepaliveTier keepalive) {
  EXPECT_EQ(got.cls, cls);
  EXPECT_EQ(got.read_once, read_once);
  EXPECT_EQ(got.max_message_bytes, max_message_bytes);
  EXPECT_EQ(got.read_timeout, read_timeout);
  EXPECT_EQ(got.keepalive, keepalive);
}

class PeerAccessTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    mesh_ = std::move(*created);
    node_ = std::make_unique<RecordingPorts>(*mesh_->runtime_a);
    bob_ = mesh_->peer_id_b;
    public_ = "/ip4/203.0.113.7/udp/443/adp/2/p2p/" + bob_;
    public2_ = "/ip4/203.0.113.8/udp/443/adp/2/p2p/" + bob_;
    wildcard_ = "/ip4/0.0.0.0/udp/443/adp/2/p2p/" + bob_;
    reach_.SetPorts(PeerAccess::Ports{.proven_devices_of = ProvenDevicesOf()});
  }
  void TearDown() override {
    reach_.Detach();
    node_.reset();
    mesh_.reset();
  }

  std::function<Addrs(const std::string&)> ProvenDevicesOf() {
    return [this](const std::string& account) { return proven_[account]; };
  }
  bool Booked(const std::string& key) const { return mesh_->runtime_a->GetLinkSnapshot(key).has_endpoint; }
  std::optional<std::string> Preferred(const std::string& key) const {
    return mesh_->runtime_a->PreferredMultiaddr(key);
  }
  /** A's link to B, up. */
  void Link() {
    ASSERT_TRUE(mesh_->runtime_a->RegisterEndpoint(bob_, mesh_->ma_b));
    mesh_->runtime_a->EnsureAssociation(bob_, [](pp::amp::LinkRoe) {});
    mesh_->PumpUntil([this] { return mesh_->runtime_a->IsConnected(bob_); }, 2000);
    ASSERT_TRUE(mesh_->runtime_a->IsConnected(bob_));
  }

  std::unique_ptr<mesh::test::AmpMeshHarness> mesh_;
  std::unique_ptr<RecordingPorts> node_;
  PeerAccess reach_;
  /** An account's devices that proved themselves its own. */
  std::map<std::string, Addrs> proven_;
  std::string bob_;
  std::string public_;
  std::string public2_;
  std::string wildcard_;
};

Addrs Ranked(const Addrs& addrs) {
  return mesh::RankAmpDialMultiaddrs(addrs, mesh::CollectAmpDialLocalContext());
}

// The wire as released peers see it: each transport's protocol id and the policy its port opens with, and the policy
// a peer's channel is bound with (a request kept open for its reply).
TEST_F(PeerAccessTest, TheTransportsOpenAndServeTheirProtocolsWithTheReleasedPolicies) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  ASSERT_EQ(node_->record.made.size(), 2u);
  EXPECT_EQ(node_->record.made[0].first, "/pp/rpc/chat/1.0.0");
  EXPECT_EQ(node_->record.made[1].first, "/pp/account-card/1.0.0");
  using pp::amp::AmpChannelLimits;
  using pp::amp::ChannelClass;
  using pp::amp::KeepaliveTier;
  constexpr auto k8s = std::chrono::milliseconds(8000);
  for (const auto& [protocol, policy] : node_->record.made) {
    SCOPED_TRACE(protocol);
    ExpectPolicy(policy, ChannelClass::Control, true, AmpChannelLimits::kMaxChatStreamJsonBytes, k8s,
                 KeepaliveTier::None);
  }
  ExpectPolicy(AmpDirectChatTransport::InboundPolicy(), ChannelClass::Control, false,
               AmpChannelLimits::kMaxChatStreamJsonBytes, k8s, KeepaliveTier::None);
  ExpectPolicy(AmpAccountCardTransport::InboundPolicy(), ChannelClass::Control, false,
               AmpChannelLimits::kMaxChatStreamJsonBytes, k8s, KeepaliveTier::None);
}

TEST_F(PeerAccessTest, TheTransportsServeTheirPortsAndStopServingThem) {
  EXPECT_FALSE(reach_.Attached());
  EXPECT_FALSE(reach_.Attach(nullptr)) << "no node: no attach";
  ASSERT_TRUE(reach_.Attach(node_.get()));
  EXPECT_TRUE(reach_.Attached());
  EXPECT_EQ(reach_.Node(), node_.get());
  EXPECT_NE(reach_.DirectChat(), nullptr);
  EXPECT_NE(reach_.AccountCards(), nullptr);
  EXPECT_EQ(node_->record.served, (std::set<std::string>{"/pp/rpc/chat/1.0.0", "/pp/account-card/1.0.0"}));
  EXPECT_TRUE(reach_.Attach(node_.get())) << "the same node again: kept";
  EXPECT_EQ(node_->record.made.size(), 2u);

  reach_.Detach();
  EXPECT_FALSE(reach_.Attached());
  EXPECT_TRUE(node_->record.served.empty()) << "they stop serving before the mesh goes";
  EXPECT_EQ(reach_.DirectChat(), nullptr);
  EXPECT_EQ(reach_.AccountCards(), nullptr);
}

// Held like messaging's transports (PeerTransports' rules): a send or a card fetch that took the transport before a
// detach keeps an empty shell, which answers "detached" at once on the caller's thread and reaches no one.
TEST_F(PeerAccessTest, DirectChatAndTheCardsHeldAcrossADetachAnswerDetached) {
  Link();
  ASSERT_TRUE(reach_.Attach(node_.get(), [](std::function<void()> task) { task(); }));
  const std::shared_ptr<IDirectMessageClient> chat = reach_.DirectChat();
  const std::shared_ptr<IAccountCardExchange> cards = reach_.AccountCards();
  ASSERT_TRUE(chat && cards);
  EXPECT_TRUE(chat->IsPeerReachable(bob_));

  reach_.Detach();
  EXPECT_EQ(reach_.DirectChat(), nullptr);
  EXPECT_FALSE(chat->IsPeerReachable(bob_)) << "a shell reaches no one";
  EXPECT_FALSE(chat->IsPeerConnected(bob_));
  std::optional<DirectSendRoe> sent;
  chat->SendEnvelopeAsync(bob_, RelayEnvelope{}, [&sent](DirectSendRoe value) { sent = std::move(value); });
  ASSERT_TRUE(sent.has_value()) << "answered at once, on this thread";
  ASSERT_FALSE(*sent);
  EXPECT_EQ(sent->error().GetCode(), DirectSendErr::NotStarted);
  EXPECT_NE(sent->error().message.find("detached"), std::string::npos) << sent->error().message;

  std::optional<Roe<AccountCardReply>> fetched;
  cards->FetchAsync(bob_, AccountCardRequest{},
                    [&fetched](Roe<AccountCardReply> value) { fetched = std::move(value); });
  ASSERT_TRUE(fetched.has_value()) << "answered at once";
  ASSERT_FALSE(*fetched);
  EXPECT_NE(fetched->error().message.find("detached"), std::string::npos) << fetched->error().message;
  EXPECT_TRUE(node_->record.served.empty()) << "a shell serves nothing";
}

// A send takes the transport from the getter on its own thread while the setup thread attaches and detaches: the
// getter's read and the transport it hands out are safe against both (the race is the read itself, not only the use).
TEST_F(PeerAccessTest, SendsRacingAttachAndDetachAreSafe) {
  std::atomic<bool> stop{false};
  std::atomic<int> answered{0};
  std::vector<std::thread> senders;
  for (int t = 0; t < 4; ++t) {
    senders.emplace_back([&] {
      while (!stop.load(std::memory_order_acquire)) {
        if (const std::shared_ptr<IDirectMessageClient> chat = reach_.DirectChat()) {
          (void)chat->IsPeerReachable("peer-nobody");
          chat->SendEnvelopeAsync("peer-nobody", RelayEnvelope{},
                                  [&answered](const DirectSendRoe&) { answered.fetch_add(1); });
        }
        (void)reach_.AccountCards();
        (void)reach_.Reaches("peer-nobody");
      }
    });
  }
  for (int round = 0; round < 200; ++round) {
    ASSERT_TRUE(reach_.Attach(node_.get(), [](std::function<void()> task) { task(); }));
    reach_.Detach();
  }
  stop.store(true, std::memory_order_release);
  for (std::thread& sender : senders) {
    sender.join();
  }
  EXPECT_FALSE(reach_.Attached());
  EXPECT_TRUE(node_->record.served.empty());
}

// A send that copied the targets before a detach may still call them on its own thread: Detach waits for that call,
// and once it returns the hooks reach neither PeerAccess nor its ports (the owner may let both go).
TEST_F(PeerAccessTest, DetachWaitsForAHookInProgressAndQuietsTheRest) {
  std::mutex mu;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  std::atomic<int> asked{0};
  PeerAccess::Ports ports;
  ports.devices_of = [&](const std::string&) {
    asked.fetch_add(1);
    std::unique_lock lock(mu);
    entered = true;
    cv.notify_all();
    cv.wait(lock, [&] { return release; });
    return std::vector<std::string>{"device-1"};
  };
  reach_.SetPorts(std::move(ports));
  ASSERT_TRUE(reach_.Attach(node_.get(), [](std::function<void()> task) { task(); }));
  const PeerTargets targets = reach_.Targets();

  std::vector<std::string> during;
  std::thread send([&] { during = targets.PeerIdsOf("account:bob"); });
  {
    std::unique_lock lock(mu);
    cv.wait(lock, [&] { return entered; });
  }
  std::atomic<bool> detached{false};
  std::thread detach([&] {
    reach_.Detach();
    detached.store(true);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(detached.load()) << "Detach waits for the call in progress";
  {
    std::lock_guard lock(mu);
    release = true;
  }
  cv.notify_all();
  send.join();
  detach.join();
  EXPECT_TRUE(detached.load());
  EXPECT_EQ(during, (std::vector<std::string>{"device-1"})) << "the call in progress finished as it began";

  EXPECT_TRUE(targets.PeerIdsOf("account:bob").empty()) << "after Detach: no PeerIds";
  EXPECT_EQ(targets.ReachOf(bob_, bob_), PeerReach::ExistingLinkOnly);
  EXPECT_EQ(asked.load(), 1) << "the ports are not asked after Detach";
}

TEST_F(PeerAccessTest, ReachAndLinkAreTheDirectChatsAndNothingWhileDetached) {
  Link();
  EXPECT_FALSE(reach_.Reaches(bob_));
  EXPECT_FALSE(reach_.Linked(bob_));
  ASSERT_TRUE(reach_.Attach(node_.get()));
  EXPECT_TRUE(reach_.Linked(bob_));
  EXPECT_TRUE(reach_.Reaches(bob_));
  EXPECT_FALSE(reach_.Linked(mesh_->peer_id_a + "x"));
}

TEST_F(PeerAccessTest, UndialableAdpHostsNeverReachTheDialBook) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoint(bob_, wildcard_);
  EXPECT_FALSE(Booked(bob_));
  reach_.RegisterEndpoints(bob_, {wildcard_, public_, public2_, ""});
  EXPECT_TRUE(Booked(bob_));
  EXPECT_EQ(Preferred(bob_), public_) << "an ADP list goes in at once, best first (B28)";
  reach_.RegisterEndpoints("", {public2_});
  EXPECT_EQ(Preferred(bob_), public_) << "no key: nothing booked";
}

TEST_F(PeerAccessTest, NothingIsBookedWhileDetached) {
  reach_.RegisterEndpoint(bob_, public_);
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.Detach();
  reach_.RegisterEndpoint(bob_, public_);
  EXPECT_FALSE(Booked(bob_));
}

// A port opens by PeerId: an address registered under an account is booked under the PeerId it names, never under the
// account, and the account names that PeerId while no card of it is kept.
TEST_F(PeerAccessTest, AnAccountsAddressesAreBookedUnderThePeerIdTheyName) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoints("account:bob", {public_});
  EXPECT_FALSE(Booked("account:bob"));
  EXPECT_EQ(Preferred(bob_), public_);
  EXPECT_EQ(reach_.PeerIdsOf("account:bob"), (std::vector<std::string>{bob_}));
  EXPECT_EQ(reach_.PeerIdsOf(bob_), (std::vector<std::string>{bob_})) << "a PeerId names itself";
}

TEST_F(PeerAccessTest, AnAddressNamingNoPeerIdIsBookedNowhere) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  const std::string unnamed = "/ip4/203.0.113.9/udp/443/adp/2";
  EXPECT_FALSE(mesh_->runtime_a->RegisterEndpoint(bob_, unnamed)) << "Amp's dial book takes none: nothing is lost here";
  EXPECT_FALSE(mesh_->runtime_a->RegisterEndpoints(bob_, {unnamed}));
  reach_.RegisterEndpoints("account:bob", {unnamed});
  EXPECT_TRUE(reach_.PeerIdsOf("account:bob").empty());
  reach_.RegisterEndpoints("account:bob", {unnamed, public_});
  EXPECT_EQ(Preferred(bob_), public_) << "the rest of the list is booked";
  reach_.RegisterEndpoints(mesh_->peer_id_a, {unnamed});
  EXPECT_FALSE(Booked("account:bob"));
  EXPECT_FALSE(Booked(mesh_->peer_id_a));
}

TEST_F(PeerAccessTest, DirectoryNodesAreBookedRankedForThisDevice) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  mesh::MeshDirectoryNode node;
  node.peer_id = bob_;
  node.multiaddrs = {public2_, public_};
  mesh::MeshDirectoryNode bare;
  bare.peer_id = mesh_->peer_id_a;
  reach_.RegisterNodeEndpoints({node, bare});
  const Addrs ranked = Ranked(node.multiaddrs);
  ASSERT_FALSE(ranked.empty());
  EXPECT_EQ(Preferred(bob_), ranked.front());
  EXPECT_FALSE(Booked(mesh_->peer_id_a)) << "a node with no addresses is skipped";
}

Contact ContactAt(const std::string& account, std::vector<core::DirectoryDevice> endpoints) {
  Contact contact;
  contact.ids = {core::ContactId{.kind = core::ContactIdKind::Account, .value = account, .primary = true}};
  contact.remote.endpoints = std::move(endpoints);
  return contact;
}

TEST_F(PeerAccessTest, AContactsAddressesAreBookedUnderItsProvenDevices) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  const Contact bob =
      ContactAt("account:bob", {core::DirectoryDevice{.peer_id = bob_, .multiaddrs = {public2_, public_}}});
  reach_.NoteContact(bob);
  EXPECT_FALSE(Booked(bob_)) << "the contact names it; nothing proved it yet";
  EXPECT_EQ(reach_.PeerIdsOf("account:bob"), (std::vector<std::string>{bob_}));

  proven_["account:bob"] = {bob_};
  reach_.NoteContact(bob);
  EXPECT_EQ(Preferred(bob_), Ranked({public2_, public_}).front());
  EXPECT_FALSE(Booked("account:bob"));
  EXPECT_EQ(reach_.PeerIdsOf("account:bob"), (std::vector<std::string>{bob_}));

  Contact nobody; // no Account ID: no key
  nobody.multiaddrs = {public_};
  reach_.NoteContact(nobody);
  EXPECT_TRUE(reach_.PeerIdsOf("").empty());
}

// A contact's addresses are for its account's proven devices: nothing it says books an address for another PeerId.
TEST_F(PeerAccessTest, AContactsAddressesAreBookedForItsOwnDevicesAlone) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  const std::string carol = mesh_->peer_id_a; // another PeerId
  const std::string carols = "/ip4/203.0.113.20/udp/443/adp/2/p2p/" + carol;
  proven_ = {{"account:bob", {bob_}}, {"account:carol", {carol}}};
  reach_.RegisterEndpoints(bob_, {public_});
  const core::DirectoryDevice own{.peer_id = carol, .multiaddrs = {public2_, carols}};
  const core::DirectoryDevice stated{.peer_id = bob_, .multiaddrs = {public2_}};
  const core::DirectoryDevice crossed{.peer_id = bob_, .multiaddrs = {carols}};
  Contact flat = ContactAt("account:carol", {});
  flat.multiaddrs = {public2_, carols};

  reach_.NoteContact(ContactAt("account:carol", {stated, crossed}));
  EXPECT_EQ(Preferred(bob_), public_);
  EXPECT_FALSE(Booked(carol)) << "an address is taken under the PeerId it is stated for";
  reach_.NoteContact(flat);
  EXPECT_EQ(Preferred(bob_), public_);
  EXPECT_EQ(Preferred(carol), carols) << "a list that states no PeerId: each address by the one it names";
  reach_.NoteContact(ContactAt("account:carol", {own}));
  EXPECT_EQ(Preferred(bob_), public_);
  EXPECT_EQ(Preferred(carol), carols);
}

// Whoever lists them: an address registered for a PeerId is that PeerId's or nobody's.
TEST_F(PeerAccessTest, AnAddressForAPeerIdNamesThatPeerId) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  const std::string other = mesh_->peer_id_a;
  mesh::MeshDirectoryNode node;
  node.peer_id = other;
  node.multiaddrs = {public_};
  reach_.RegisterNodeEndpoints({node});
  reach_.RegisterRankedEndpoints(other, {public_});
  reach_.RegisterEndpoint(other, public_);
  EXPECT_FALSE(Booked(bob_));
  EXPECT_FALSE(Booked(other));
}

/** A contact of one device, with where it listens. */
Contact ContactAt(const std::string& account, const std::string& device, const Addrs& addrs) {
  return ContactAt(account, {core::DirectoryDevice{.peer_id = device, .multiaddrs = addrs}});
}

// The dial book is bounded: a contact's device it let go is still one to pick, and has its addresses again when it is
// opened to.
TEST_F(PeerAccessTest, AContactTheFullDialBookLetGoIsBookedAgainForAnOpen) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public2_, public_}));
  const std::string elsewhere = "/ip4/203.0.113.20/udp/443/adp/2/p2p/" + mesh_->peer_id_a;
  int others = 0;
  while (Booked(bob_) && others < 100'000) {
    ASSERT_TRUE(mesh_->runtime_a->RegisterEndpoint("other:" + std::to_string(others++), elsewhere));
  }
  ASSERT_FALSE(Booked(bob_)) << "the book holds a bounded number of keys";

  const PeerTargets targets = reach_.Targets();
  EXPECT_EQ(targets.Pick(node_->Guest(), "account:bob"), bob_);
  EXPECT_TRUE(reach_.Reaches("account:bob"));
  EXPECT_TRUE(reach_.LinkSnapshot("account:bob").has_endpoint);
  EXPECT_TRUE(reach_.LinkSnapshot("account:bob").has_own_endpoint);
  EXPECT_EQ(reach_.LinkOf("account:bob").phase, PeerLinkPhase::Idle);
  EXPECT_FALSE(Booked(bob_)) << "a read books nothing";

  EXPECT_EQ(targets.PickToOpen(node_->Guest(), "account:bob"), bob_);
  EXPECT_EQ(Preferred(bob_), Ranked({public2_, public_}).front());
}

TEST_F(PeerAccessTest, AWarmOfAContactTheDialBookLetGoBooksItFirst) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  for (const DirectChatEvent event : {DirectChatEvent::Opened, DirectChatEvent::RetryAsked}) {
    mesh_->runtime_a->UnregisterEndpoint(bob_);
    ASSERT_FALSE(Booked(bob_));
    reach_.NoteDirectChat("account:bob", event);
    EXPECT_EQ(Preferred(bob_), public_);
  }
  EXPECT_EQ(node_->record.prefetched, (Addrs{bob_}));
  EXPECT_EQ(node_->record.tried_now, (Addrs{bob_}));
}

// What the book has for a device may be newer than what its contact said: it stays as it is.
TEST_F(PeerAccessTest, AnAddressTheDialBookHasIsNotReplacedByTheKeptOne) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  reach_.RegisterEndpoints(bob_, {public2_});
  EXPECT_EQ(reach_.Targets().PickToOpen(node_->Guest(), "account:bob"), bob_);
  EXPECT_EQ(Preferred(bob_), public2_);
}

// An address booked for a device on another peer's word is not the device's own: a chat picks no device by it, and its
// link is shown as if the address were not there.
TEST_F(PeerAccessTest, AnAddressOnAnothersWordIsNoWayOfAChat) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  ASSERT_TRUE(mesh_->runtime_a->AppendEndpoint(bob_, public2_));
  ASSERT_TRUE(Booked(bob_));
  const PeerTargets targets = reach_.Targets();
  EXPECT_EQ(targets.Pick(node_->Guest(), bob_), "");
  EXPECT_EQ(targets.PickToOpen(node_->Guest(), bob_), "");
  EXPECT_FALSE(reach_.Reaches(bob_));
  EXPECT_FALSE(reach_.LinkSnapshot(bob_).has_endpoint);
  EXPECT_FALSE(reach_.LinkSnapshot(bob_).has_own_endpoint);
  EXPECT_EQ(reach_.LinkOf(bob_).phase, PeerLinkPhase::Unavailable);

  reach_.RegisterEndpoints(bob_, {public_});
  EXPECT_EQ(targets.Pick(node_->Guest(), bob_), bob_);
  EXPECT_TRUE(reach_.Reaches(bob_));
  EXPECT_TRUE(reach_.LinkSnapshot(bob_).has_endpoint);
  EXPECT_TRUE(reach_.LinkSnapshot(bob_).has_own_endpoint);
  EXPECT_EQ(reach_.LinkOf(bob_).phase, PeerLinkPhase::Idle);
}

// Of two devices of an account, the one with an address of its own is opened to and shown, not the one before it that
// has only a booked one.
TEST_F(PeerAccessTest, TheDeviceWithAnAddressOfItsOwnIsPickedBeforeABookedOne) {
  const std::string laptop = mesh_->peer_id_a;
  reach_.SetPorts(PeerAccess::Ports{.devices_of = [&](const std::string&) { return Addrs{bob_, laptop}; },
                                    .proven_devices_of = ProvenDevicesOf()});
  ASSERT_TRUE(reach_.Attach(node_.get()));
  ASSERT_TRUE(mesh_->runtime_a->AppendEndpoint(bob_, public2_));
  ASSERT_TRUE(mesh_->runtime_a->RegisterEndpoint(laptop, "/ip4/203.0.113.9/udp/443/adp/2/p2p/" + laptop));
  EXPECT_EQ(reach_.Targets().Pick(node_->Guest(), "account:bob"), laptop);
  EXPECT_EQ(reach_.LinkOf("account:bob").device, laptop);

  ASSERT_TRUE(mesh_->runtime_a->RegisterEndpoint(bob_, public_));
  EXPECT_EQ(reach_.Targets().Pick(node_->Guest(), "account:bob"), bob_);
  EXPECT_EQ(reach_.LinkOf("account:bob").device, bob_);
}

// A contact's kept addresses are booked for an open while another question's booking is there, and stay when it ends.
TEST_F(PeerAccessTest, AContactsKeptAddressesAreBookedBesideABookedOne) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  mesh_->runtime_a->UnregisterEndpoint(bob_);
  ASSERT_TRUE(mesh_->runtime_a->AppendEndpoint(bob_, public2_));
  ASSERT_EQ(Preferred(bob_), public2_);
  EXPECT_TRUE(reach_.LinkSnapshot("account:bob").has_endpoint) << "the kept one";
  EXPECT_TRUE(reach_.LinkSnapshot("account:bob").has_own_endpoint);
  EXPECT_EQ(reach_.LinkOf("account:bob").phase, PeerLinkPhase::Idle);

  EXPECT_EQ(reach_.Targets().PickToOpen(node_->Guest(), "account:bob"), bob_);
  EXPECT_EQ(mesh_->runtime_a->HeldMultiaddr(bob_), public_);
  EXPECT_EQ(Preferred(bob_), public_) << "its own goes first";
  ASSERT_TRUE(mesh_->runtime_a->RemoveEndpoint(bob_, public2_));
  EXPECT_EQ(Preferred(bob_), public_);
  EXPECT_TRUE(mesh_->runtime_a->GetLinkSnapshot(bob_).has_own_endpoint);
}

// Kept or not, an address is dialed only for whom the gate lets us reach; and only a contact's are kept.
TEST_F(PeerAccessTest, KeptAddressesAreAContactsAndAskTheGate) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoints(bob_, {public_}); // not a contact's: a directory node, a seed
  mesh_->runtime_a->UnregisterEndpoint(bob_);
  EXPECT_EQ(reach_.Targets().PickToOpen(node_->Guest(), bob_), "");

  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  mesh_->runtime_a->UnregisterEndpoint(bob_);
  mesh::AddressDisclosureGate gate; // nothing published: nobody
  reach_.SetAddressDisclosure(&gate);
  EXPECT_EQ(reach_.Targets().PickToOpen(node_->Guest(), "account:bob"), "");
  EXPECT_FALSE(reach_.LinkSnapshot("account:bob").has_endpoint);
  EXPECT_FALSE(reach_.LinkSnapshot("account:bob").has_own_endpoint);
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  EXPECT_FALSE(Booked(bob_));
  reach_.Detach();
}

// What is kept is what may be booked: a contact's word for a device not proven its account's is not kept either.
TEST_F(PeerAccessTest, OnlyAProvenDevicesAddressesAreKept) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  proven_["account:carol"] = {mesh_->peer_id_a}; // another device
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  reach_.NoteContact(ContactAt("account:carol", bob_, {public2_}));
  EXPECT_EQ(reach_.Targets().PickToOpen(node_->Guest(), bob_), "");
  EXPECT_FALSE(Booked(bob_));

  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  reach_.NoteContact(ContactAt("account:carol", bob_, {public2_}));
  mesh_->runtime_a->UnregisterEndpoint(bob_);
  EXPECT_EQ(reach_.Targets().PickToOpen(node_->Guest(), bob_), bob_);
  EXPECT_EQ(Preferred(bob_), public_);
}

TEST_F(PeerAccessTest, TargetsHeldAcrossADetachNameAndBookNobody) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  proven_["account:bob"] = {bob_};
  reach_.NoteContact(ContactAt("account:bob", bob_, {public_}));
  mesh_->runtime_a->UnregisterEndpoint(bob_);
  const PeerTargets targets = reach_.Targets();
  reach_.Detach();
  EXPECT_EQ(targets.PickToOpen(node_->Guest(), "account:bob"), "");
  targets.BookAgain(bob_);
  EXPECT_FALSE(Booked(bob_));
}

// A peer outside the address-disclosure audience is reached only over a link already up; the audience (by its account
// or the device's PeerId) with the mesh's full reach.
TEST_F(PeerAccessTest, TheGateSaysHowEachPeerIdMayBeReached) {
  EXPECT_EQ(reach_.ReachOf("account:bob", bob_), PeerReach::Full) << "no gate: everyone";
  mesh::AddressDisclosureGate gate;
  reach_.SetAddressDisclosure(&gate);
  EXPECT_EQ(reach_.ReachOf("account:bob", bob_), PeerReach::ExistingLinkOnly) << "nothing published: nobody";
  mesh::AddressDisclosurePolicy policy;
  policy.contacts = {"account:bob"};
  gate.Publish(policy);
  EXPECT_EQ(reach_.ReachOf("account:bob", bob_), PeerReach::Full) << "its account is a contact";
  EXPECT_EQ(reach_.ReachOf(bob_, bob_), PeerReach::ExistingLinkOnly) << "by its PeerId alone: not in the audience";
  policy.contacts = {bob_};
  gate.Publish(policy);
  EXPECT_EQ(reach_.ReachOf("account:other", bob_), PeerReach::Full) << "the device itself is";
}

TEST_F(PeerAccessTest, AnAddressOutsideTheAudienceShowsAsNone) {
  mesh::AddressDisclosureGate gate;
  reach_.SetAddressDisclosure(&gate);
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoints("account:bob", {public_});
  EXPECT_FALSE(reach_.LinkSnapshot("account:bob").has_endpoint) << "an address we may not dial";
  EXPECT_FALSE(reach_.LinkSnapshot("account:bob").has_own_endpoint);
  EXPECT_FALSE(reach_.Reaches("account:bob"));
  mesh::AddressDisclosurePolicy policy;
  policy.contacts = {"account:bob"};
  gate.Publish(policy);
  EXPECT_TRUE(reach_.LinkSnapshot("account:bob").has_endpoint);
  EXPECT_TRUE(reach_.LinkSnapshot("account:bob").has_own_endpoint);
  EXPECT_TRUE(reach_.Reaches("account:bob"));
}

TEST_F(PeerAccessTest, WarmingMarksTheResolvedPeerIdsAndDialsOnlyThoseItMayReach) {
  mesh::AddressDisclosureGate gate;
  reach_.SetAddressDisclosure(&gate);
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoints("account:bob", {public_});
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  reach_.NoteDirectChat("account:bob", DirectChatEvent::RetryAsked);
  EXPECT_TRUE(node_->record.warmed.empty()) << "outside the audience, with no link: nothing to keep warm";
  EXPECT_TRUE(node_->record.prefetched.empty()) << "outside the audience: never dialed";
  EXPECT_TRUE(node_->record.tried_now.empty());
  mesh::AddressDisclosurePolicy policy;
  policy.contacts = {"account:bob"};
  gate.Publish(policy);
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  EXPECT_EQ(node_->record.warmed, (std::vector<std::string>{bob_})) << "the warm mark goes on the device's link";
  EXPECT_EQ(node_->record.prefetched, (std::vector<std::string>{bob_}));

  reach_.Detach();
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  EXPECT_EQ(node_->record.prefetched.size(), 1u) << "detached: nothing to warm";
}

// A peer outside the audience that has a link with us is kept warm on it, and not dialed.
TEST_F(PeerAccessTest, ALinkThatIsUpIsWarmedWhoeverItIsWith) {
  mesh::AddressDisclosureGate gate;
  reach_.SetAddressDisclosure(&gate);
  ASSERT_TRUE(reach_.Attach(node_.get()));
  Link();
  reach_.NoteDirectChat(bob_, DirectChatEvent::Opened);
  EXPECT_EQ(node_->record.warmed, (std::vector<std::string>{bob_}));
  EXPECT_TRUE(node_->record.prefetched.empty());
}

// A message over a link keeps a warm mark; on its own it marks and dials nobody (only an opened chat does).
TEST_F(PeerAccessTest, AnExchangeAloneWarmsAndDialsNobody) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoints("account:bob", {public_});
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Exchanged);
  reach_.NoteDirectChat(bob_, DirectChatEvent::Exchanged);
  EXPECT_TRUE(node_->record.warmed.empty());
  EXPECT_TRUE(node_->record.prefetched.empty());
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  EXPECT_EQ(node_->record.warmed, (std::vector<std::string>{bob_}));
  EXPECT_EQ(node_->record.prefetched, (std::vector<std::string>{bob_}));
}

// The link view's retry asks the port to try now, past a failed dial's wait; an opened chat only prefetches. Both warm,
// and both dial only a peer this node may reach.
TEST_F(PeerAccessTest, ARetryTriesNowWhereAnOpenedChatPrefetches) {
  ASSERT_TRUE(reach_.Attach(node_.get()));
  reach_.RegisterEndpoints("account:bob", {public_});
  reach_.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  EXPECT_EQ(node_->record.prefetched, (std::vector<std::string>{bob_}));
  EXPECT_TRUE(node_->record.tried_now.empty()) << "opening a chat keeps to the dial's wait";
  reach_.NoteDirectChat("account:bob", DirectChatEvent::RetryAsked);
  EXPECT_EQ(node_->record.tried_now, (std::vector<std::string>{bob_}));
  EXPECT_EQ(node_->record.prefetched.size(), 1u) << "a retry is the try-now dial alone";
  EXPECT_EQ(node_->record.warmed, (std::vector<std::string>{bob_, bob_})) << "both warm the link";

  reach_.Detach();
  reach_.NoteDirectChat("account:bob", DirectChatEvent::RetryAsked);
  EXPECT_EQ(node_->record.tried_now.size(), 1u) << "detached: nothing to dial";
}

// The chat's view of a link, in records' words: the device it is to and its phase.
TEST_F(PeerAccessTest, ALinkIsShownByItsDeviceAndPhase) {
  EXPECT_EQ(reach_.LinkOf("account:bob").phase, PeerLinkPhase::Unavailable) << "detached";
  ASSERT_TRUE(reach_.Attach(node_.get()));
  EXPECT_EQ(reach_.LinkOf("account:bob").phase, PeerLinkPhase::Unavailable) << "no device known";
  reach_.RegisterEndpoints("account:bob", {public_});
  const PeerLink idle = reach_.LinkOf("account:bob");
  EXPECT_EQ(idle.phase, PeerLinkPhase::Idle);
  EXPECT_EQ(idle.device, bob_);
  Link();
  const PeerLink linked = reach_.LinkOf("account:bob");
  EXPECT_EQ(linked.phase, PeerLinkPhase::Linked);
  EXPECT_EQ(linked.device, bob_);
  EXPECT_FALSE(linked.carried) << "straight to the device";
}

TEST_F(PeerAccessTest, AnAccountIsReachedOverALinkToADeviceItsOwnerNames) {
  std::vector<std::string> devices_asked;
  reach_.SetPorts(PeerAccess::Ports{.inbound = {}, .devices_of = [this, &devices_asked](const std::string& account) {
                                      devices_asked.push_back(account);
                                      return account == "account:bob" ? std::vector<std::string>{bob_}
                                                                      : std::vector<std::string>{};
                                    }});
  ASSERT_TRUE(reach_.Attach(node_.get()));
  EXPECT_FALSE(reach_.Linked("account:bob"));
  Link();
  EXPECT_TRUE(reach_.Linked("account:bob")) << "a link to one of the devices its kept card lists";
  EXPECT_TRUE(reach_.Reaches("account:bob"));
  EXPECT_FALSE(devices_asked.empty());
  EXPECT_EQ(devices_asked.front(), "account:bob");
}

/** An account's kept card, as the owner answers for it: none until `devices` is set. */
class AccountDevicesTest : public PeerAccessTest {
protected:
  void SetUp() override {
    PeerAccessTest::SetUp();
    reach_.SetPorts(PeerAccess::Ports{.inbound = {},
                                      .devices_of =
                                          [this](const std::string& account) {
                                            asked_.push_back(account);
                                            return account == kBob ? devices_ : Addrs{};
                                          },
                                      .proven_devices_of = ProvenDevicesOf()});
    ASSERT_TRUE(reach_.Attach(node_.get()));
    other_ = mesh_->peer_id_a; // another PeerId, with no link to it
    other_addr_ = "/ip4/203.0.113.20/udp/443/adp/2/p2p/" + other_;
  }

  static constexpr const char* kBob = "account:bob";
  Addrs devices_;
  std::vector<std::string> asked_;
  std::string other_;
  std::string other_addr_;
};

// With no card the PeerIds its contact and its addresses named stand for the account; the card kept later takes over.
TEST_F(AccountDevicesTest, ACardKeptLaterSaysWhichDevicesAreTheAccounts) {
  reach_.RegisterEndpoints(kBob, {public_, other_addr_});
  EXPECT_EQ(reach_.PeerIdsOf(kBob), (Addrs{bob_, other_})) << "no card kept: the ones named, in the order learned";
  devices_ = {other_};
  EXPECT_EQ(reach_.PeerIdsOf(kBob), (Addrs{other_}));
  devices_ = {other_, "", bob_, other_};
  EXPECT_EQ(reach_.PeerIdsOf(kBob), (Addrs{other_, bob_})) << "in the card's order, each once";
}

// Registered under an account, an address is for a device its kept card lists; while none is kept, for the one it names.
TEST_F(AccountDevicesTest, AnAddressForAnAccountIsForADeviceItsCardLists) {
  devices_ = {other_};
  reach_.RegisterEndpoints(kBob, {public_, other_addr_});
  EXPECT_FALSE(Booked(bob_));
  EXPECT_EQ(Preferred(other_), other_addr_);
  devices_ = {};
  reach_.RegisterEndpoints(kBob, {public_});
  EXPECT_EQ(Preferred(bob_), public_);
}

// A PeerId the kept card does not list is not the account's, whatever its contact names and though a link to it is up.
TEST_F(AccountDevicesTest, ALinkToADeviceTheCardDoesNotListIsNotTheAccounts) {
  devices_ = {other_};
  Contact bob;
  bob.ids = {core::ContactId{.kind = core::ContactIdKind::Account, .value = kBob, .primary = true}};
  bob.remote.endpoints = {core::DirectoryDevice{.peer_id = bob_, .multiaddrs = {public_}}};
  reach_.NoteContact(bob);
  Link();
  EXPECT_TRUE(reach_.Linked(bob_)) << "the link itself is up";
  EXPECT_FALSE(reach_.Linked(kBob));
  EXPECT_FALSE(reach_.Reaches(kBob));
  EXPECT_EQ(reach_.Targets().Pick(node_->Guest(), kBob), "");
  const PeerLink shown = reach_.LinkOf(kBob);
  EXPECT_EQ(shown.device, other_) << "the link shown is a listed device's";
  EXPECT_NE(shown.phase, PeerLinkPhase::Linked);
  reach_.NoteDirectChat(kBob, DirectChatEvent::Opened);
  EXPECT_EQ(node_->record.prefetched, (Addrs{other_})) << "and an opened chat warms the listed ones alone";
}

TEST_F(AccountDevicesTest, AListedDeviceWithAnAddressIsPickedOverAnUnlistedLink) {
  devices_ = {other_};
  reach_.RegisterEndpoints(kBob, {public_, other_addr_});
  Link();
  EXPECT_EQ(reach_.Targets().Pick(node_->Guest(), kBob), other_);
}

// A device its account added: not the account's until the card that lists it is kept, then picked.
TEST_F(AccountDevicesTest, ANewDeviceIsPickedOnceTheCardThatListsItIsKept) {
  devices_ = {other_};
  reach_.RegisterEndpoints(kBob, {public_});
  Link();
  EXPECT_NE(reach_.Targets().Pick(node_->Guest(), kBob), bob_);
  devices_ = {other_, bob_};
  EXPECT_EQ(reach_.Targets().Pick(node_->Guest(), kBob), bob_);
  EXPECT_TRUE(reach_.Linked(kBob));
  EXPECT_EQ(reach_.LinkOf(kBob).device, bob_);
}

// A PeerId is itself alone: a link to another is not a link to it.
TEST_F(AccountDevicesTest, APeerIdNamesItselfAlone) {
  devices_ = {bob_};
  Link();
  EXPECT_EQ(reach_.PeerIdsOf(other_), (Addrs{other_}));
  EXPECT_FALSE(reach_.Linked(other_));
  EXPECT_EQ(reach_.Targets().Pick(node_->Guest(), other_), "");
  EXPECT_TRUE(asked_.empty()) << "no card is asked for a PeerId";
}

} // namespace
} // namespace pp::net_binding
