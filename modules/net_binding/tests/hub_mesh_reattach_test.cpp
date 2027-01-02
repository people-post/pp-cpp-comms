#include "messaging/hub/ConversationsHub.h"
#include "net_binding/AmpChatHistoryTransport.h"
#include "net_binding/AmpDirectChatTransport.h"
#include "net_binding/AmpRelayTransport.h"
#include "net_binding/HubMeshOwner.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/PeerRequestAuth.h"
#include "delivery/SenderCardEntry.h"
#include "delivery/types/MessagingJson.h"

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/InboundReply.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/people/CardKeys.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"
#include "crypto/PeerId.h"
#include "common/Logger.h"
#include "common/Utilities.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/reach/MeshReachPorts.h"
#include "mesh/testing/mesh_harness_support.h"
#include "messaging/testing/TestAccount.h"
#include "peer_rpc/PeerPort.h"
#include "peer_rpc/PeerRpc.h"

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

ProfileStorage InMemoryStorage() {
  return {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex};
}

/**
 * The app's mesh owner, as little as the hub reads of it: a wall-clock UDP mesh on 127.0.0.1 driven by its own pump,
 * its connectivity wired as the app's (the hub's transports open on its ports).
 */
class LoopbackMeshOwner : public HubMeshOwner {
public:
  /** `keys`: the device's own; none: new ones. */
  Roe<void> Start(Roe<MlDsaKeyPair> keys = MlDsa::GenerateKeyPair()) {
    if (!keys) {
      return keys.error();
    }
    auto peer_id = pp::crypto::PeerIdFromMlDsaPublicKey(keys->public_key);
    if (!peer_id) {
      return peer_id.error();
    }
    auto bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V4(127, 0, 0, 1, 0));
    if (!bound) {
      return Error(bound.error().message);
    }
    pp::amp::AmpStack::Config cfg;
    cfg.identity.ml_dsa_secret_key = std::move(keys->secret_key);
    cfg.identity.ml_dsa_public_key = std::move(keys->public_key);
    cfg.local_peer_id = *peer_id;
    cfg.link_config = mesh::test::AmpMeshTestLinkConfig();
    std::shared_ptr<pp::adp::DatagramIo> io = std::move(*bound);
    auto stack = pp::amp::AmpStack::Create(std::move(io), std::make_shared<pp::adp::WallClock>(), std::move(cfg));
    if (!stack) {
      return Error(stack.error().message);
    }
    (*stack)->Start();
    (*stack)->Runtime().SetAcceptInbound(true);
    auto ma = pp::amp::FormatAdpMultiaddr((*stack)->LocalEndpoint(), *peer_id);
    if (!ma) {
      return Error(ma.error().message);
    }
    host_ = std::make_unique<mesh::MeshHost>(AppRuntimeMeshExecutors(), MetricsRegistry::Global());
    if (auto attached = mesh::test::AttachAmpStack(*host_, std::move(*stack), *ma, mesh::test::AttachDrive::MeshPump);
        !attached) {
      return attached.error();
    }
    mesh::MeshConnectivityDeps deps;
    deps.mesh = [host = host_.get()]() { return host; };
    connectivity_.SetDeps(std::move(deps));
    connectivity_.Wire();
    return {};
  }
  /** The app's order: after the hub let go of the mesh. */
  void Stop() {
    if (!host_) {
      return;
    }
    connectivity_.InvalidateAsyncOps();
    host_->Stop();
    connectivity_.ResetAfterMeshStop();
    connectivity_.Clear();
    host_.reset();
  }

  /** Who may learn our address, as the app's session publishes it. */
  void PublishAudience(mesh::DirectAudience audience) {
    mesh::AddressDisclosurePolicy policy;
    policy.audience = audience;
    disclosure_.Publish(std::move(policy));
  }

  mesh::MeshHost* Host() override { return host_.get(); }
  mesh::MeshConnectivity& Connectivity() override { return connectivity_; }
  const mesh::AddressDisclosureGate& AddressDisclosure() const override { return disclosure_; }
  mesh::ReachabilitySnapshot Reachability() const override { return {}; }
  std::string LastError() const override { return {}; }
  void RunReachabilityProbe(bool) override {}
  void TryUpnpPortMapping() override {}
  size_t LinkCount() const override { return 0; }
  void SetOnReachabilityUpdated(std::function<void()>) override {}

private:
  std::unique_ptr<mesh::MeshHost> host_;
  mesh::MeshConnectivity connectivity_;
  mesh::AddressDisclosureGate disclosure_;
};

/** The app's session, asked to close while the first unlock brings the local stack up. */
struct ClosesInTheFirstUnlock final : HubLifecycleListener {
  explicit ClosesInTheFirstUnlock(ConversationsHub& hub) : hub(hub) {}
  void OnMessagingBuilt() override { ++built; }
  void OnLocalStackReady() override {
    if (++unlocks == 1) {
      hub.RequestShutdown();
    }
  }
  ConversationsHub& hub;
  int built = 0;
  int unlocks = 0;
};

/**
 * A hub on an in-memory profile with its secrets unlocked, its local stack up and a running mesh to attach to, as the
 * app's profile session has them. Run under the sanitizers, a holder still reaching a transport that went is reported.
 */
struct HubOnAMesh {
  HubOnAMesh() : data_dir_(std::filesystem::temp_directory_path() / ("pp_hub_mesh_reattach_" + util::GenerateUuid())) {}
  ~HubOnAMesh() {
    hub_.Free();
    runtimes_.CloseProfile();
    profile_.reset();
    secrets_.Shutdown();
    mesh_.Stop(); // the mesh outlives the hub, as the app's owner does
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  void Open() {
    std::filesystem::create_directories(data_dir_);
    auto started = mesh_.Start();
    ASSERT_TRUE(started) << started.error().message;
    ASSERT_TRUE(secrets_.Initialize(data_dir_.string()));
    hub_->BindSecrets(secrets_);
    hub_->SetMeshOwner(&mesh_);
    auto opened = ProfileData::Open(InMemoryStorage(), data_dir_.string(), "");
    ASSERT_TRUE(opened) << opened.error().message;
    profile_ = std::move(*opened);
    ClosesInTheFirstUnlock session(*hub_);
    if (first_unlock_given_up_) {
      hub_->SetLifecycleListener(&session);
    }
    runtimes_.OpenProfile(*profile_);
    auto initialized = hub_->Initialize(HubSettings{}, *profile_);
    ASSERT_TRUE(initialized) << initialized.error().message;
    ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
    if (first_unlock_given_up_) {
      ASSERT_FALSE(hub_->EnsureMessagingReady());
      hub_->CancelShutdownRequest(); // the app gave the closing up
    }
    auto ready = hub_->EnsureMessagingReady();
    ASSERT_TRUE(ready) << ready.error().message;
    if (first_unlock_given_up_) {
      hub_->SetLifecycleListener(nullptr);
      ASSERT_EQ(session.unlocks, 2);
      ASSERT_EQ(session.built, 1); // Initialize's, and no other
    }
  }

  /** As the app's profile session closes: messaging lets go of the mesh first, then the hub goes. */
  void Close() {
    hub_->DetachFromMesh();
    hub_->Shutdown();
  }

  std::string Account() const { return profile_->identity->Get()->account_id; }
  /** A private chat with `account`, its shared secret agreed. */
  Roe<Thread> ChatWith(const std::string& account) {
    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = account;
    target.channel = ThreadChannel::E2e;
    auto thread = profile_->threads->FindOrCreateDirectThread(target, "contact:" + account, "A contact");
    if (!thread) {
      return thread;
    }
    PeerSessionRecord session;
    session.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(*thread));
    session.session_epoch = 1;
    session.master_psk_b64 = Base64Encode(ByteVector(32, 7));
    session.psk_verified_at = 1;
    if (auto saved = profile_->peer_sessions->Save(session); !saved) {
      return saved.error();
    }
    return thread;
  }
  /** The chat's message `seq`, as its sender (kLocalSelfContactId: us) and the one it came to keep it. */
  bool Keep(const Thread& thread, const uint64_t seq, const std::string& sender, const MessageDelivery delivery) {
    ThreadMessage message;
    message.id = "message-" + std::to_string(seq);
    message.thread_id = thread.id;
    message.sender_contact_id = sender;
    message.text = "hello";
    message.timestamp = static_cast<int64_t>(seq);
    message.delivery = delivery;
    message.relay_visible = true;
    message.sender_seq = seq;
    message.session_epoch = 1;
    return static_cast<bool>(profile_->threads->AppendMessage(message));
  }

  std::filesystem::path data_dir_;
  LoopbackMeshOwner mesh_;
  ProfileSecretsEngine secrets_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
  bool first_unlock_given_up_ = false;
};

class HubMeshReattachTest : public ::testing::Test, protected HubOnAMesh {
protected:
  void SetUp() override { Open(); }
};

// A re-attach (the session's RefreshMeshCapabilities, a mesh restart) replaces the transports while the profile is
// unlocked: the profile's key reaches only the new peer blob transport, at the attach and at every lock and unlock
// after it, never the one the attach replaced.
TEST_F(HubMeshReattachTest, AReattachWhileUnlockedHandsTheProfileKeyOnlyToTheNewTransports) {
  ASSERT_TRUE(hub_->AttachToMesh());
  EXPECT_TRUE(hub_->IsMeshReady());
  ASSERT_TRUE(hub_->AttachToMesh()); // the attach hands the key out again (it is unlocked)
  EXPECT_TRUE(hub_->IsMeshReady());

  secrets_.Lock();
  ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
  Close();
}

// A stop takes the transports down while the profile is unlocked: a lock after it reaches none of them.
TEST_F(HubMeshReattachTest, ALockAfterTheMeshStoppedReachesNoTransportTheStopTookDown) {
  ASSERT_TRUE(hub_->AttachToMesh());
  hub_->DetachFromMesh();

  secrets_.Lock();
  ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
  ASSERT_TRUE(hub_->AttachToMesh()); // and the next attach hands the key to the new ones
  Close();
}

/** The workers run from before the hub is made until after it is gone. */
struct RunningRuntime {
  RunningRuntime() { AppRuntime::Initialize(AppRuntimeConfig{}); }
  ~RunningRuntime() { AppRuntime::Shutdown(); }
};

class HubMeshReachTest : private RunningRuntime, public HubMeshReattachTest {
protected:
  /** The workers finish first, as the app's profile session has them: a posted job reaches into the hub. */
  void Close() {
    ASSERT_TRUE(AppRuntime::QuiesceForTeardown(std::chrono::seconds(10)));
    HubMeshReattachTest::Close();
    AppRuntime::ReopenAfterTeardown();
  }
};

/** A new device's PeerId; empty when the keys could not be made. */
std::string SomePeerId() {
  auto keys = MlDsa::GenerateKeyPair();
  auto peer_id = keys ? pp::crypto::PeerIdFromMlDsaPublicKey(keys->public_key) : Roe<std::string>(std::string());
  return peer_id ? *peer_id : std::string();
}

/** Reaches that may punch, and those by a circuit alone, as they were asked for; each finds the peer. */
class CountingCircuitReach final : public mesh::ICircuitHopReach {
public:
  mesh::CircuitReachRoe TryEnsureHopReachable(const std::string& /*hop*/) override { return {}; }
  mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string& peer) override {
    std::lock_guard lock(mu);
    any_way.push_back(peer);
    return {};
  }
  void TryEnsureCircuitOnlyAsync(const std::string& peer, mesh::CircuitReachDone done,
                                 std::vector<std::string> /*advertised_relays*/) override {
    {
      std::lock_guard lock(mu);
      over_a_relay.push_back(peer);
    }
    done({});
  }

  std::mutex mu;
  std::vector<std::string> any_way;
  std::vector<std::string> over_a_relay;
};

// A device outside the audience is reached by a circuit alone, and the answer is told.
TEST_F(HubMeshReachTest, ADeviceOutsideTheAudienceIsReachedOverARelay) {
  ASSERT_TRUE(hub_->AttachToMesh());
  CountingCircuitReach circuit;
  mesh_.Connectivity().BindTestPath(nullptr, &circuit);
  const std::string device = SomePeerId();
  mesh_.PublishAudience(mesh::DirectAudience::Contacts);
  auto answer = std::make_shared<std::atomic<int>>(-1);
  hub_->MeshMessaging().Network().ReachDevice(device, [answer](const bool reached) { answer->store(reached ? 1 : 0); });
  for (int i = 0; i < 1000 && answer->load() < 0; ++i) {
    AppRuntime::RunUIAndOwnerTasks();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(answer->load(), 1);
  mesh_.Connectivity().BindTestPath(nullptr, nullptr);
  std::lock_guard lock(circuit.mu);
  EXPECT_EQ(circuit.over_a_relay, std::vector<std::string>{device});
  EXPECT_TRUE(circuit.any_way.empty());
  Close();
}

// Reaching a device for its account's card keeps to the audience: inside it a punch is asked for, outside it none is.
TEST_F(HubMeshReachTest, ADeviceOutsideTheAudienceIsReachedWithoutAPunch) {
  ASSERT_TRUE(hub_->AttachToMesh());
  std::mutex mu;
  std::vector<std::string> punched;
  mesh_.Connectivity().SetSignalingPunch(
      [&](const std::string& target, const std::vector<std::string>& /*ours*/, std::function<void(Roe<void>)> done) {
        {
          std::lock_guard lock(mu);
          punched.push_back(target);
        }
        done(Error("no signalling here"));
      });
  // The punches asked for while `device` was reached; each reach answers.
  const auto punches_reaching = [&](const std::string& device) {
    {
      std::lock_guard lock(mu);
      punched.clear();
    }
    auto answered = std::make_shared<std::atomic<bool>>(false);
    hub_->MeshMessaging().Network().ReachDevice(device, [answered](bool /*reached*/) { answered->store(true); });
    for (int i = 0; i < 3000 && !answered->load(); ++i) {
      AppRuntime::RunUIAndOwnerTasks();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(answered->load());
    std::lock_guard lock(mu);
    return punched;
  };
  const std::string inside = SomePeerId();
  const std::string outside = SomePeerId();
  ASSERT_FALSE(inside.empty() || outside.empty());
  mesh_.PublishAudience(mesh::DirectAudience::Everyone);
  EXPECT_EQ(punches_reaching(inside), std::vector<std::string>{inside});
  mesh_.PublishAudience(mesh::DirectAudience::Contacts);
  EXPECT_EQ(punches_reaching(outside), std::vector<std::string>{});
  mesh_.Connectivity().SetSignalingPunch({});
  Close();
}

// Through the whole hub and the mesh's own dial book: a contact's device is dialed at the address its contact gives once
// the device is proven its account's.
TEST_F(HubMeshReachTest, AContactsAddressIsBookedOnceItsDeviceIsProven) {
  constexpr int64_t kCardAt = 1'000;
  ASSERT_TRUE(hub_->AttachToMesh());
  const test::TestAccount bo = test::TestAccount::Make();
  const std::string& device = bo.device.peer_id;
  ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bo.DeviceCard(kCardAt), util::NowUnixMs(), "directory"));
  Contact contact;
  contact.id = "bo";
  contact.ids = {core::ContactId{.kind = core::ContactIdKind::Account, .value = bo.account_id, .primary = true}};
  contact.remote.endpoints = {
      core::DirectoryDevice{.peer_id = device, .multiaddrs = {"/ip4/203.0.113.7/udp/443/adp/2/p2p/" + device}}};
  const std::unique_ptr<PeerPorts> ports = MeshPeerPorts(mesh_.Connectivity());
  const auto booked = [&] {
    hub_->MeshMessaging().RegisterContactDirectEndpoints(contact);
    const std::optional<pp::amp::AmpGuest> guest = ports->Guest();
    return guest && guest->GetLinkSnapshot(device).has_endpoint;
  };
  EXPECT_FALSE(booked());
  ASSERT_TRUE(profile_->peer_cards->NoteDeviceProven(bo.account_id, device, kCardAt));
  for (int i = 0; i < 1000 && !booked(); ++i) { // the lane tells what the book holds
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(booked());
  Close();
}

// Through the whole hub and its mesh port: what we answer a contact's history request with names our newest card, as
// signed, and the next card once there is one.
TEST_F(HubMeshReachTest, AHistoryAnswerNamesOurNewestCard) {
  LoopbackMeshOwner theirs;
  ASSERT_TRUE(theirs.Start());
  for (LoopbackMeshOwner* owner : {&mesh_, &theirs}) {
    owner->Host()->SetAddressDisclosure(&owner->AddressDisclosure());
    owner->PublishAudience(mesh::DirectAudience::Everyone);
  }
  ASSERT_TRUE(hub_->AttachToMesh());
  const test::TestAccount bo = test::TestAccount::Make();
  ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bo.DeviceCard(1'000), util::NowUnixMs(), "directory"));

  const auto thread = ChatWith(bo.account_id);
  ASSERT_TRUE(thread);
  ASSERT_TRUE(Keep(*thread, 1, kLocalSelfContactId, MessageDelivery::Relayed));

  const std::string our_address = mesh_.Host()->AmpListenMultiaddr();
  const std::string our_device = mesh::PeerIdFromAdpMultiaddr(our_address).value_or("");
  const std::string their_device = mesh::PeerIdFromAdpMultiaddr(theirs.Host()->AmpListenMultiaddr()).value_or("");
  const std::string our_signing_key =
      TypedKeyB64(pp::crypto::BlobKind::kSignaturePublicKey, profile_->identity->Get()->public_key_b64).value();
  ASSERT_TRUE(theirs.Connectivity().Dial()->RegisterEndpoint(our_device, our_address));
  const std::unique_ptr<PeerPorts> ports = MeshPeerPorts(theirs.Connectivity());
  const std::shared_ptr<PeerPort> port = ports->Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy());
  OwnCards& own = hub_->MeshMessaging().OwnAccountCards();
  const auto our_card_at = [&own] { return own.Card(util::NowUnixMs()).value().issued_at; };
  // A card may be issued anew while it is asked (the mesh has just come up): named is one held meanwhile.
  const auto names_our_card = [&] {
    const int64_t held_before = our_card_at();
    ChatHistoryRequest request;
    request.requester_identity_kind = "account";
    request.requester_identity_value = bo.account_id;
    request.peer_identity_kind = "account";
    request.peer_identity_value = profile_->identity->Get()->account_id;
    request.channel = ThreadChannel::E2e;
    request.session_epoch = 1;
    request.limit = 10;
    request.order = "asc";
    ASSERT_TRUE(PeerRequestAuth::Sign(request, bo.account_id, their_device, util::NowUnixMs(),
                                      [&bo](const std::vector<uint8_t>& bytes) { return bo.Sign(bytes); }));
    const std::string json = DumpJson(ChatHistoryRequestToJson(request));
    const peer_rpc::PeerRpcRoe answer =
        peer_rpc::AskPeerAndWait(port, peer_rpc::PeerRpcRequest{.peer_id = our_device,
                                                                .reach = peer_rpc::PeerReach::Full,
                                                                .frames = {{json.begin(), json.end()}},
                                                                .timeout = std::chrono::seconds(10)});
    ASSERT_TRUE(answer) << answer.error().message;
    const auto root = TryParseObject(std::string(answer->begin(), answer->end()));
    ASSERT_TRUE(root);
    const auto response = ChatHistoryResponseFromJson(*root);
    ASSERT_TRUE(response) << response.error().message;
    ASSERT_EQ(response->messages.size(), 1u);
    const RelayEnvelope& envelope = response->messages.front();
    EXPECT_TRUE(EnvelopeSigner::Receive(envelope, our_signing_key).accepted());
    const std::optional<int64_t> named = SenderCardOf(envelope.ext);
    ASSERT_TRUE(named);
    EXPECT_GE(*named, held_before);
    EXPECT_LE(*named, our_card_at());
  };
  names_our_card();
  const int64_t first = our_card_at();
  ASSERT_TRUE(profile_->identity->Modify([](LocalIdentity& identity) {
    identity.nickname = "renamed";
    return true;
  }));
  ASSERT_GT(our_card_at(), first);
  names_our_card();

  Close();
  theirs.Stop();
}

// Through two whole hubs, each on its device's own node: the gap a message of theirs that failed leaves with us ends by
// the word of their device, which the kept card of their account names.
TEST_F(HubMeshReachTest, AGapEndsByTheWordOfTheDeviceItsSendersCardNames) {
  HubOnAMesh them;
  ASSERT_NO_FATAL_FAILURE(them.Open());
  for (HubOnAMesh* side : {static_cast<HubOnAMesh*>(this), &them}) { // the device's keys are there once it is unlocked
    side->mesh_.Stop();
    const auto secret = side->profile_->identity->GetDeviceMlDsaPrivateKey();
    const auto open = side->profile_->identity->GetDeviceMlDsaPublicKey();
    ASSERT_TRUE(secret && open);
    MlDsaKeyPair keys;
    keys.secret_key = *secret;
    keys.public_key = *open;
    const auto started = side->mesh_.Start(std::move(keys));
    ASSERT_TRUE(started) << started.error().message;
    side->mesh_.Host()->SetAddressDisclosure(&side->mesh_.AddressDisclosure());
    side->mesh_.PublishAudience(mesh::DirectAudience::Everyone);
    ASSERT_TRUE(side->hub_->AttachToMesh());
  }
  const auto keep_card = [](HubOnAMesh& of, HubOnAMesh& with) {
    const auto card = of.hub_->MeshMessaging().OwnAccountCards().Card(util::NowUnixMs());
    return card && with.profile_->peer_cards->AddAccountCard(*card, util::NowUnixMs(), "directory");
  };
  ASSERT_TRUE(keep_card(them, *this) && keep_card(*this, them));

  const auto theirs = them.ChatWith(Account());
  const auto ours = ChatWith(them.Account());
  ASSERT_TRUE(theirs && ours);
  ASSERT_TRUE(them.Keep(*theirs, 1, kLocalSelfContactId, MessageDelivery::Relayed));
  ASSERT_TRUE(them.Keep(*theirs, 2, kLocalSelfContactId, MessageDelivery::Failed));
  ASSERT_TRUE(them.Keep(*theirs, 3, kLocalSelfContactId, MessageDelivery::Relayed));
  for (const uint64_t seq : {1u, 3u}) {
    ASSERT_TRUE(Keep(*ours, seq, ours->participant_contact_ids.front(), MessageDelivery::Local));
  }
  PeerSyncState gap = DefaultPeerSyncState();
  gap.contiguous_peer_seq = 1;
  gap.loaded_min_seq = 1;
  gap.loaded_max_seq = 3;
  gap.phase = PeerSyncPhase::Gap;
  ASSERT_TRUE(profile_->threads->SetPeerSyncState(ours->id, 1, gap));

  const std::string address = them.mesh_.Host()->AmpListenMultiaddr();
  const std::string device = mesh::PeerIdFromAdpMultiaddr(address).value_or("");
  ASSERT_TRUE(mesh_.Connectivity().Dial()->RegisterEndpoint(device, address));
  const std::unique_ptr<PeerPorts> ports = MeshPeerPorts(mesh_.Connectivity());
  for (int i = 0; i < 1000 && !ports->Guest()->GetLinkSnapshot(device).has_endpoint; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  auto answer = std::make_shared<std::optional<Roe<ChatSyncResult>>>(); // told on the UI's turn, ours here
  hub_->MeshMessaging().RetryGapSync(ours->id, [answer](Roe<ChatSyncResult> result) { *answer = std::move(result); });
  for (int i = 0; i < 3000 && !answer->has_value(); ++i) {
    AppRuntime::RunUIAndOwnerTasks();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_TRUE(answer->has_value());
  ASSERT_TRUE(**answer) << (*answer)->error().message;
  EXPECT_TRUE((**answer)->empty_gap_closed);
  const PeerSyncState state = profile_->threads->GetPeerSyncState(ours->id, 1).value();
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
  EXPECT_EQ(state.contiguous_peer_seq, 3u);

  ASSERT_TRUE(AppRuntime::QuiesceForTeardown(std::chrono::seconds(10)));
  them.Close();
  HubMeshReattachTest::Close();
  AppRuntime::ReopenAfterTeardown();
}

/** How many control copies over a link the outbox said have failed, in this process. */
class FailedControlCopies final : public logging::Handler {
public:
  static int Count() {
    static const std::shared_ptr<FailedControlCopies> lines = [] {
      auto made = std::make_shared<FailedControlCopies>();
      logging::getLogger("DeliveryOutbox").addHandler(made);
      return made;
    }();
    return lines->count_.load();
  }
  void emit(logging::Level, const std::string&, const std::string& message) override {
    count_ += message.find("control direct copy failed") != std::string::npos ? 1 : 0;
  }

private:
  std::atomic<int> count_{0};
};

/** The app's session as the hub's listener: on the way down the node stops, and goes, before messaging does. */
struct StopsTheNode final : HubLifecycleListener {
  StopsTheNode(ConversationsHub& hub, LoopbackMeshOwner& node) : hub(hub), node(node) {}
  void StopMesh() override {
    hub.DetachFromMesh();
    node.Stop();
  }
  void OnMessagingDropped() override { failed_as_messaging_goes = FailedControlCopies::Count(); }
  ConversationsHub& hub;
  LoopbackMeshOwner& node;
  std::optional<int> failed_as_messaging_goes;
};

/**
 * A hub with a control message on its way over a live link to a contact's device, which holds its answer back. The
 * link, the channel and both nodes are real.
 */
class HubSendWaitingTest : public HubMeshReachTest {
protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(HubMeshReachTest::SetUp());
    const test::TestAccount bo = test::TestAccount::Make();
    const std::string& device = bo.device.peer_id;
    MlDsaKeyPair keys;
    keys.secret_key = bo.device.signing_secret;
    keys.public_key = bo.device.signing_public;
    ASSERT_TRUE(theirs_.Start(std::move(keys)));
    for (LoopbackMeshOwner* owner : {&mesh_, &theirs_}) {
      owner->Host()->SetAddressDisclosure(&owner->AddressDisclosure());
      owner->PublishAudience(mesh::DirectAudience::Everyone);
    }
    their_ports_ = MeshPeerPorts(theirs_.Connectivity());
    server_ = their_ports_->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy());
    ASSERT_TRUE(server_->Serve([this](pp::amp::PortChannel channel) {
      (void)channel.session->SetPolicy(AmpDirectChatTransport::InboundPolicy());
      channel.session->SetFrameHandler([this, own = channel.session](Roe<std::vector<uint8_t>> frame) {
        ++(frame ? came_ : ended_);
        return static_cast<bool>(frame); // it stays open, unanswered
      });
    }));
    ASSERT_TRUE(hub_->AttachToMesh());
    ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bo.DeviceCard(1'000), util::NowUnixMs(), "directory"));
    ASSERT_TRUE(mesh_.Connectivity().Dial()->RegisterEndpoint(device, theirs_.Host()->AmpListenMultiaddr()));
    const std::unique_ptr<PeerPorts> ports = MeshPeerPorts(mesh_.Connectivity());
    ASSERT_TRUE(Until([&] { return ports->Guest()->GetLinkSnapshot(device).has_endpoint; }));
    ports->Prefetch(device);
    ASSERT_TRUE(Until([&] { return ports->Guest()->IsConnected(device); }));
    their_account_ = bo.account_id;
    ASSERT_NO_FATAL_FAILURE(SendAndSeeItCome());
    ASSERT_EQ(ended_.load(), 0);
  }

  void SendAndSeeItCome() {
    const int before = came_.load();
    ThreadMessage control;
    control.id = util::GenerateUuid();
    control.text = "call_invite";
    control.content_type = ChatContentType::System;
    control.timestamp = util::NowUnixMs();
    const auto sent = hub_->MeshMessaging().SendControl(their_account_, control, /*urgent=*/true);
    ASSERT_TRUE(sent) << sent.error().message;
    ASSERT_TRUE(Until([&] { return came_.load() > before; }));
  }

  static bool Until(const std::function<bool()>& met) {
    for (int i = 0; i < 2000 && !met(); ++i) {
      AppRuntime::RunUIAndOwnerTasks();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return met();
  }

  std::atomic<int> came_{0};
  std::atomic<int> ended_{0};
  std::string their_account_;
  LoopbackMeshOwner theirs_;
  std::unique_ptr<PeerPorts> their_ports_;
  std::shared_ptr<PeerPort> server_;
};

// The end of the send's channel comes once the hub is gone: it reaches nothing of it.
TEST_F(HubSendWaitingTest, AChannelThatEndsAfterTheHubIsGoneReachesNothingOfIt) {
  Close();
  theirs_.Stop();
  mesh_.Stop();
}

// The node stops inside the hub's way down, as the app's session stops it: the send ends while messaging is still
// there.
TEST_F(HubSendWaitingTest, ANodeStoppedOnTheWayDownEndsItsSendsBeforeMessagingGoes) {
  const int failed = FailedControlCopies::Count();
  StopsTheNode session(*hub_, mesh_);
  hub_->SetLifecycleListener(&session);
  ASSERT_TRUE(AppRuntime::QuiesceForTeardown(std::chrono::seconds(10)));
  hub_->Shutdown();
  hub_->SetLifecycleListener(nullptr);
  AppRuntime::ReopenAfterTeardown();
  EXPECT_EQ(mesh_.Host(), nullptr);
  EXPECT_EQ(session.failed_as_messaging_goes, failed + 1);
  theirs_.Stop();
}

/**
 * The app's session as the hub's listener, whose app is asked to close just as messaging attached to the mesh: an ask
 * for a chat's history is under way then, and waits for a worker.
 */
struct ClosesAtTheAttach final : HubLifecycleListener {
  ClosesAtTheAttach(ConversationsHub& hub, LoopbackMeshOwner& node, std::string chat)
      : hub(hub), node(node), chat(std::move(chat)) {}
  void OnMeshAttached() override {
    const std::shared_future<void> held = let_go.get_future().share();
    for (int i = 0; i < 64; ++i) { // more than there are workers
      AppRuntime::PostWorkerNormal([held] { held.wait(); });
    }
    hub.MeshMessaging().SyncWithPeer(chat, [this](const Roe<ChatSyncResult>&) { ++answers; });
    hub.RequestShutdown();
  }
  void StopMesh() override {
    ++stops;
    hub.DetachFromMesh();
    node.Stop();
  }
  ConversationsHub& hub;
  LoopbackMeshOwner& node;
  const std::string chat;
  std::promise<void> let_go;
  std::atomic<int> answers{0};
  int stops = 0;
};

// The app closes while messaging attaches to the mesh, a step of messaging's waiting for a worker. The step runs, then
// the way down goes on as at any close.
TEST_F(HubMeshReachTest, AShutdownAskedDuringTheAttachWaitsForMessagingsSteps) {
  const auto chat = ChatWith(test::TestAccount::Make().account_id);
  ASSERT_TRUE(chat);
  ClosesAtTheAttach session(*hub_, mesh_, chat->id);
  hub_->SetLifecycleListener(&session);
  (void)hub_->AttachToMesh();
  session.let_go.set_value();
  ASSERT_TRUE(AppRuntime::QuiesceForTeardown(std::chrono::seconds(10)));
  hub_->Shutdown();
  hub_->SetLifecycleListener(nullptr);
  AppRuntime::ReopenAfterTeardown();
  EXPECT_EQ(mesh_.Host(), nullptr);
  EXPECT_EQ(session.stops, 1);
}

// The same, but the work under way does not end in time and the app gives the closing up: messaging goes on as it was,
// attached to the same mesh, and a message still goes.
TEST_F(HubSendWaitingTest, AShutdownGivenUpAfterTheAttachLeavesMessagingSending) {
  const auto chat = ChatWith(test::TestAccount::Make().account_id);
  ASSERT_TRUE(chat);
  ClosesAtTheAttach session(*hub_, mesh_, chat->id);
  hub_->SetLifecycleListener(&session);
  const MeshDeliveryOrchestrator* const before = hub_->MeshMessagingOrNull();
  (void)hub_->AttachToMesh();
  EXPECT_FALSE(AppRuntime::QuiesceForTeardown(std::chrono::milliseconds(50)));
  AppRuntime::ReopenAfterTeardown();
  hub_->CancelShutdownRequest();
  session.let_go.set_value();
  ASSERT_EQ(hub_->MeshMessagingOrNull(), before);
  EXPECT_TRUE(hub_->IsMessagingReady());
  EXPECT_TRUE(hub_->IsMeshReady());
  EXPECT_EQ(session.stops, 0);
  SendAndSeeItCome();
  Close();
  hub_->SetLifecycleListener(nullptr);
  theirs_.Stop();
}

/** As HubSendWaitingTest, messaging brought up by the unlock after one that was given up. */
class HubSecondUnlockTest : public HubSendWaitingTest {
protected:
  HubSecondUnlockTest() { first_unlock_given_up_ = true; }
};

TEST_F(HubSecondUnlockTest, AMessageGoesAfterAnUnlockThatWasGivenUp) {
  SendAndSeeItCome();
  Close();
  theirs_.Stop();
}

// A relay of ours is called at its address while the audience is our contacts (PeerReach::Service).
TEST(HubMeshRelayTest, ARelayOfOursIsCalledWhateverTheAudience) {
  const RunningRuntime workers;
  LoopbackMeshOwner relay;
  LoopbackMeshOwner us;
  for (LoopbackMeshOwner* owner : {&relay, &us}) {
    auto started = owner->Start();
    ASSERT_TRUE(started) << started.error().message;
    owner->Host()->SetAddressDisclosure(&owner->AddressDisclosure()); // as the app's
    owner->PublishAudience(mesh::DirectAudience::Contacts);
  }
  const std::string address = relay.Host()->AmpListenMultiaddr();
  const std::string relay_id = mesh::PeerIdFromAdpMultiaddr(address).value_or("");
  ASSERT_FALSE(relay_id.empty());
  std::unique_ptr<PeerPorts> served = MeshPeerPorts(relay.Connectivity());
  std::unique_ptr<PeerPorts> ours = MeshPeerPorts(us.Connectivity());
  const std::shared_ptr<PeerPort> server = served->Port(kRpcRelayProtocolId, RelayCallPolicy());
  ASSERT_TRUE(server->Serve([&relay](pp::amp::PortChannel channel) {
    (void)channel.session->SetPolicy(amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy()));
    channel.session->SetFrameHandler([&relay, own = channel.session](Roe<std::vector<uint8_t>> frame) {
      if (!frame) {
        return false;
      }
      const std::string answer = R"({"status":200,"body":{}})";
      amp::MakeInboundReply(own, [&relay](std::function<void()> fn) {
        (void)relay.Host()->IoLane()->Post(std::move(fn));
      })->Send(std::vector<uint8_t>(answer.begin(), answer.end()));
      return true;
    });
  }));

  AmpRelayTransport transport(ours->Port(kRpcRelayProtocolId, RelayCallPolicy()), relay_id, {address});
  const Roe<RelayAnswer> answer = transport.Call("ping", Object());

  EXPECT_TRUE(answer) << answer.error().message;
  if (answer) {
    EXPECT_EQ(answer->status, 200);
  }
  server->StopServing();
  us.Stop();
  relay.Stop();
}

// The warm of a chat's peer dials an address the peer holds as its own. One booked for it on another peer's word is dialled
// by who booked it alone.
TEST(HubMeshPortTest, AWarmDialsNoAddressOnAnothersWord) {
  const RunningRuntime workers;
  LoopbackMeshOwner bob;
  LoopbackMeshOwner us;
  for (LoopbackMeshOwner* owner : {&bob, &us}) {
    auto started = owner->Start();
    ASSERT_TRUE(started) << started.error().message;
  }
  const std::string address = bob.Host()->AmpListenMultiaddr();
  const std::string device = mesh::PeerIdFromAdpMultiaddr(address).value_or("");
  ASSERT_FALSE(device.empty());
  const std::unique_ptr<PeerPorts> ports = MeshPeerPorts(us.Connectivity());
  const auto link = [&] { return ports->Guest()->GetLinkSnapshot(device); };
  const auto lane_done = [&us] { // what was posted before this has run
    std::promise<void> done;
    (void)us.Connectivity().Lane()->Post([&done] { done.set_value(); });
    done.get_future().wait();
  };
  const auto until = [](const std::function<bool()>& met) {
    for (int i = 0; i < 1000 && !met(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return met();
  };

  auto booking = us.Connectivity().Dial()->BookBehind(device, "/ip4/203.0.113.7/udp/443/adp/2/p2p/" + device,
                                                      mesh::IDialRegistry::kBookBehindMost);
  ASSERT_TRUE(booking) << booking.error().message;
  ASSERT_TRUE(until([&] { return link().has_endpoint; }));
  ports->Prefetch(device);
  ports->TryNow(device);
  lane_done();
  lane_done(); // a dial the first turn posted
  EXPECT_EQ(link().phase, pp::amp::PeerLinkPhase::Idle);

  ASSERT_TRUE(us.Connectivity().Dial()->RegisterEndpoint(device, address));
  ports->Prefetch(device);
  EXPECT_TRUE(until([&] { return link().phase == pp::amp::PeerLinkPhase::Connected; })) << "its own, the booking open";
  us.Stop();
  bob.Stop();
}

// What a registration publishes for us is the owner's to decide (records-off-network R4, the hub off the host): the
// mesh's listen address while everyone may learn it, nothing to a narrower audience, nothing once the mesh is gone.
TEST(HubMeshOwnerTest, TheOwnerPublishesItsAddressOnlyToEveryoneAndOnlyWhileItRuns) {
  LoopbackMeshOwner owner;
  EXPECT_FALSE(owner.Running());
  EXPECT_TRUE(owner.PublishedAddresses().empty()) << "no mesh";
  auto started = owner.Start();
  ASSERT_TRUE(started) << started.error().message;
  EXPECT_TRUE(owner.Running());
  for (const mesh::DirectAudience narrower :
       {mesh::DirectAudience::Contacts, mesh::DirectAudience::Friendly, mesh::DirectAudience::Nobody}) {
    owner.PublishAudience(narrower);
    EXPECT_TRUE(owner.PublishedAddresses().empty()) << static_cast<int>(narrower);
  }
  owner.PublishAudience(mesh::DirectAudience::Everyone);
  const std::vector<std::string> published = owner.PublishedAddresses();
  const std::vector<std::string> advertised = owner.Host()->AdvertisedListenMultiaddrs();
  EXPECT_EQ(published, advertised.empty() ? std::vector<std::string>{owner.Host()->AmpListenMultiaddr()} : advertised)
      << "what the mesh advertises, else its listen address";
  EXPECT_FALSE(published.empty());
  owner.Stop();
  EXPECT_FALSE(owner.Running());
  EXPECT_TRUE(owner.PublishedAddresses().empty());
}

} // namespace
} // namespace pp::net_binding
