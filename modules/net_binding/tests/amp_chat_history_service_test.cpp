#include "core/people/PeerSigningKeyStore.h"
#include "core/people/CardKeys.h"
#include "net_binding/AmpChatHistoryTransport.h"
#include "net_binding/AmpChatBlobTransport.h"
#include "net_binding/PeerTransports.h"
#include "PumpedHost.h"

#include "common/runtime/AppRuntime.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/ContactsStore.h"
#include "core/people/DirectoryShadowCache.h"
#include "delivery/LocalKeysFromIdentity.h"
#include "delivery/testing/MockRelayClients.h"
#include "messaging/RelayReceivePipeline.h"
#include "messaging/hub/ChatSyncWorkflow.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "messaging/testing/TestAccount.h"
#include "peer_rpc/PeerRpc.h"

#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/types/MessagingLimits.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "mesh/testing/mesh_test_harness.h"
#include "peer_rpc/PeerPort.h"
#include "delivery/testing/PumpInBackground.h"
#include "core/people/IdentityStore.h"

#include "common/Utilities.h"

#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0xb0 + i);
  }
  return dek;
}

/** Windows CI: close SQLite before remove_all. */
class HistoryHarness {
public:
  explicit HistoryHarness(const std::string& suffix)
      : data_dir(std::filesystem::temp_directory_path() /
                 ("pp_comms_amp_history_" + suffix + "_" + util::GenerateUuid())) {
    std::filesystem::remove_all(data_dir);
    store = std::make_unique<InMemoryConversationStore>();
    identity = std::make_unique<IdentityStore>(data_dir.string(), "test");
    psk_store = std::make_unique<InMemoryPeerSessions>(*store);
    if (!identity->SetDek(TestDek()) || !psk_store->SetDek(TestDek()) || !store->SetDek(TestDek())) {
      throw std::runtime_error("dek setup failed");
    }
    if (!identity->LoadOrCreate()) {
      throw std::runtime_error("identity load failed");
    }
    {
      LocalIdentity updated = *identity->Get();
      updated.registered = true;
      if (!identity->Update(updated)) {
        throw std::runtime_error("identity update failed");
      }
    }

    ChatWith(identity->Get()->account_id); // the requester signs as this account
  }

  /** The private chat with `account`, its code set: the harness's chat from now on. */
  void ChatWith(const std::string& account) {
    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = account;
    target.channel = ThreadChannel::E2e;
    auto created = store->FindOrCreateDirectThread(target, "contact-requester", "Requester");
    if (!created) {
      throw std::runtime_error("thread create failed");
    }
    thread = *created;

    PeerSessionRecord psk;
    psk.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
    psk.session_epoch = 1;
    const auto master = HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    if (!master) {
      throw std::runtime_error("psk bytes");
    }
    psk.master_psk_b64 = Base64Encode(*master);
    psk.psk_verified_at = 1;
    if (!psk_store->Save(psk)) {
      throw std::runtime_error("psk save");
    }
  }

  ~HistoryHarness() {
    psk_store.reset();
    identity.reset();
    store.reset();
    std::filesystem::remove_all(data_dir);
  }

  /** Its device's keys, as a product gives them to its node. */
  Roe<MlDsaKeyPair> DeviceKeys() const {
    auto secret = identity->GetDeviceMlDsaPrivateKey();
    if (!secret) {
      return secret.error();
    }
    auto pub = identity->GetDeviceMlDsaPublicKey();
    if (!pub) {
      return pub.error();
    }
    MlDsaKeyPair keys;
    keys.secret_key = *secret;
    keys.public_key = *pub;
    return keys;
  }
  /** Its account's card, as a peer keeps it. */
  AccountCard Card() const {
    const LocalIdentity own = *identity->Get();
    test::TestAccount account;
    account.account_id = own.account_id;
    account.signing_public = Base64Decode(own.account_signing_public_key_b64).value();
    account.signing_secret = Base64Decode(own.account_signing_private_key_b64.Reveal()).value();
    account.kem_public = Base64Decode(own.kem_public_key_b64).value();
    account.device.signing_public = Base64Decode(own.public_key_b64).value();
    account.device.kem_public = Base64Decode(own.device_kem_public_key_b64).value();
    account.device.peer_id = pp::crypto::PeerIdFromMlDsaPublicKey(account.device.signing_public).value();
    return account.DeviceCard();
  }

  void SeedOutbound(uint64_t seq, const std::string& text, MessageDelivery delivery = MessageDelivery::Relayed) {
    ThreadMessage message;
    message.id = "out-" + std::to_string(seq);
    message.thread_id = thread.id;
    message.sender_contact_id = kLocalSelfContactId;
    message.text = text;
    message.timestamp = static_cast<int64_t>(seq);
    message.delivery = delivery;
    message.relay_visible = true;
    message.transport = MessageTransport::Local;
    message.sender_seq = seq;
    message.session_epoch = 1;
    if (!store->AppendMessage(message)) {
      throw std::runtime_error("append failed");
    }
  }

  std::filesystem::path data_dir;
  std::unique_ptr<InMemoryConversationStore> store;
  std::unique_ptr<IdentityStore> identity;
  std::unique_ptr<InMemoryPeerSessions> psk_store;
  Thread thread;
};

class AmpChatHistoryTransportTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    data_ = std::make_unique<HistoryHarness>("svc");

    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    mesh_ = std::move(*created);

    ports_a_ = peer_rpc::AmpPeerPorts(*mesh_->runtime_a);
    ports_b_ = peer_rpc::AmpPeerPorts(*mesh_->runtime_b);
    responder_history_ = std::make_unique<AmpChatHistoryTransport>(
        ports_b_->Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy()), *data_->store, *data_->identity,
        *data_->psk_store, keys_resolver_);
    client_history_ = MakeClient({});
    PeerSigningKeyRecord key;
    key.signing_public_key_b64 =
        TypedKeyB64(pp::crypto::BlobKind::kSignaturePublicKey, data_->identity->Get()->account_signing_public_key_b64)
            .value();
    key.source = "test";
    keys_.Put("account", data_->identity->Get()->account_id, key);

    // A port opens by PeerId: the responder's account names its device (B), whose address is booked under its PeerId.
    ASSERT_TRUE(static_cast<bool>(mesh_->runtime_a->RegisterEndpoint(mesh_->peer_id_b, mesh_->ma_b)));

    responder_history_->Start();
    client_history_->Start();
  }

  void TearDown() override {
    client_history_->Stop();
    responder_history_->Stop();
    client_history_.reset();
    responder_history_.reset();
    ports_a_.reset();
    ports_b_.reset();
    mesh_.reset();
    data_.reset();
  }

  /** A's client, opening to B for the responder's account (its one device). */
  std::unique_ptr<AmpChatHistoryTransport> MakeClient(AmpChatHistoryTransport::WorkerPost worker) {
    auto client = std::make_unique<AmpChatHistoryTransport>(
        ports_a_->Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy()), *data_->store, *data_->identity,
        *data_->psk_store, keys_resolver_, std::move(worker));
    client->SetLocalPeerIdForTest(mesh_->peer_id_a);
    peer_rpc::PeerTargets targets = peer_rpc::PeerTargets::Itself(peer_rpc::PeerReach::Full);
    targets.peer_ids_of = [this](const std::string& key) {
      return key == data_->identity->Get()->account_id ? std::vector<std::string>{mesh_->peer_id_b}
                                                       : std::vector<std::string>{key};
    };
    client->SetTargets(std::move(targets));
    return client;
  }

  PeerSigningKeyStore keys_;
  PeerSigningKeyResolver keys_resolver_{keys_};
  std::unique_ptr<HistoryHarness> data_;
  std::unique_ptr<mesh::test::AmpMeshHarness> mesh_;
  std::unique_ptr<peer_rpc::PeerPorts> ports_a_;
  std::unique_ptr<peer_rpc::PeerPorts> ports_b_;
  std::unique_ptr<AmpChatHistoryTransport> responder_history_;
  std::unique_ptr<AmpChatHistoryTransport> client_history_;
};

// pp-specs traffic-classes TC001: history sync is Background, on both ends — it takes only what chat, calls and
// files leave.
TEST(AmpChatHistoryTrafficTest, HistorySyncIsBackground) {
  EXPECT_EQ(pp::amp::EffectiveTrafficClass(AmpChatHistoryTransport::OpenPolicy()), pp::amp::TrafficClass::Background);
  EXPECT_EQ(pp::amp::EffectiveTrafficClass(AmpChatHistoryTransport::InboundPolicy()),
            pp::amp::TrafficClass::Background);
}

TEST_F(AmpChatHistoryTransportTest, FetchHistoryRoundTrip) {
  data_->SeedOutbound(1, "alpha");
  data_->SeedOutbound(2, "beta");

  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = "account:requester";
  request.peer_identity_kind = "account";
  request.peer_identity_value = data_->identity->Get()->account_id; // the responder: its stream, by Account ID
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.limit = 10;
  request.order = "asc";

  Roe<ChatHistoryResponse> response = Error("not asked");
  {
    // The fetch blocks, as on a worker: the harness is driven meanwhile, as a product's driver thread does.
    test::PumpInBackground pump([this] { mesh_->PumpBoth(); });
    response = client_history_->FetchChatHistory(request);
  }
  ASSERT_TRUE(response) << response.error().message;
  ASSERT_EQ(response->messages.size(), 2u);
  EXPECT_EQ(response->messages[0].sender_seq, 1u);
  EXPECT_EQ(response->messages[1].sender_seq, 2u);
  EXPECT_EQ(response->answered_by, mesh_->peer_id_b) << "the other end of the link";
}

// Long messages come page by page, each page one the channel takes.
TEST_F(AmpChatHistoryTransportTest, LongMessagesComePageByPage) {
  constexpr uint64_t kMessages = 9;
  for (uint64_t seq = 1; seq <= kMessages; ++seq) {
    data_->SeedOutbound(seq, std::string(kMaxSentTextBytes, 'a'));
  }
  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = "account:requester";
  request.peer_identity_kind = "account";
  request.peer_identity_value = data_->identity->Get()->account_id;
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.limit = 10;
  request.order = "asc";

  uint64_t next = 1;
  bool more = true;
  while (more) {
    Roe<ChatHistoryResponse> page = Error("not asked");
    {
      test::PumpInBackground pump([this] { mesh_->PumpBoth(); });
      page = client_history_->FetchChatHistory(request);
    }
    ASSERT_TRUE(page) << page.error().message;
    ASSERT_FALSE(page->messages.empty());
    for (const RelayEnvelope& envelope : page->messages) {
      EXPECT_EQ(envelope.sender_seq, next++);
    }
    request.min_sender_seq = page->cursor.next_min_sender_seq;
    more = page->has_more;
  }
  EXPECT_EQ(next, kMessages + 1);
}

// The response arrives on the io lane; it is parsed (up to a page of 100 messages) and handed to the caller on the
// worker, never inside the lane's turn.
TEST_F(AmpChatHistoryTransportTest, TheResponseIsParsedAndHandedOverOnTheWorkerNotTheLane) {
  data_->SeedOutbound(1, "alpha");
  std::mutex queue_mu;
  std::vector<std::function<void()>> worker_queue; // the test is the worker: it runs these after pumping
  client_history_->Stop();
  client_history_ = MakeClient([&](std::function<void()> task) {
    std::lock_guard lock(queue_mu);
    worker_queue.push_back(std::move(task));
  });
  client_history_->Start();

  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = "account:requester";
  request.peer_identity_kind = "account";
  request.peer_identity_value = data_->identity->Get()->account_id;
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.limit = 10;
  request.order = "asc";

  bool on_worker = false;
  std::optional<bool> handed_on_worker;
  size_t messages = 0;
  client_history_->FetchChatHistoryAsync(request, [&](Roe<ChatHistoryResponse> response) {
    handed_on_worker = on_worker && static_cast<bool>(response);
    messages = response ? response->messages.size() : 0;
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  bool queued = false;
  while (!queued && std::chrono::steady_clock::now() < deadline) {
    mesh_->PumpBoth();
    std::lock_guard lock(queue_mu);
    queued = !worker_queue.empty();
  }
  ASSERT_TRUE(queued) << "the response never came";
  EXPECT_FALSE(handed_on_worker.has_value()) << "parsed and handed over inside the lane's turn";
  std::vector<std::function<void()>> tasks;
  {
    std::lock_guard lock(queue_mu);
    tasks.swap(worker_queue);
  }
  on_worker = true;
  for (auto& task : tasks) {
    task();
  }
  on_worker = false;
  ASSERT_TRUE(handed_on_worker.has_value());
  EXPECT_TRUE(*handed_on_worker);
  EXPECT_EQ(messages, 1u);
}

/** A node's ports, recording what each was made with (Amp's underneath). */
class RecordingPorts final : public peer_rpc::PeerPorts {
public:
  explicit RecordingPorts(pp::amp::AmpRuntime& runtime) : inner_(peer_rpc::AmpPeerPorts(runtime)) {}
  std::shared_ptr<peer_rpc::PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) override {
    made.emplace_back(protocol_id, policy);
    return inner_->Port(protocol_id, std::move(policy));
  }
  std::optional<pp::amp::AmpGuest> Guest() const override { return inner_->Guest(); }
  void Prefetch(const std::string& peer_id) override { inner_->Prefetch(peer_id); }

  std::vector<std::pair<std::string, pp::amp::ChannelPolicy>> made;

private:
  std::unique_ptr<peer_rpc::PeerPorts> inner_;
};

void ExpectPolicy(const pp::amp::ChannelPolicy& got, const pp::amp::ChannelClass cls, const bool read_once,
                  const size_t max_message_bytes, const std::chrono::milliseconds read_timeout) {
  EXPECT_EQ(got.cls, cls);
  EXPECT_EQ(got.read_once, read_once);
  EXPECT_EQ(got.max_message_bytes, max_message_bytes);
  EXPECT_EQ(got.read_timeout, read_timeout);
  EXPECT_EQ(got.keepalive, pp::amp::KeepaliveTier::None);
}

/** A relay that counts the pages asked of it. */
class CountingHistoryRelay : public MockRelayClient {
public:
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    asked.fetch_add(1);
    return MockRelayClient::FetchChatHistory(request);
  }
  std::atomic<int> asked{0};
};

/** What a profile holds that a page is taken into; it goes as the profile closes. */
struct OpenProfile {
  OpenProfile(
      HistoryHarness& data, std::shared_ptr<IRelayClient> relay, std::shared_ptr<IChatHistoryPeerClient> pages,
      AccountCardLookup cards = [](const std::string&) { return std::optional<AccountCard>(); })
      : contacts(data.data_dir.string()),
        shadows(directory),
        rosters(*data.store),
        labels(contacts, messaging::PeerDisplaySourcesFrom(shadows)),
        inbox(*data.store, contacts, labels, &shadows),
        receive(*data.store, std::move(cards), *data.psk_store, LocalKeysFromIdentity(*data.identity), rosters),
        sync(*data.store, *data.identity, std::move(relay), receive, inbox, std::move(pages)) {}

  ContactsStore contacts;
  MockDirectoryClient directory;
  DirectoryShadowCache shadows;
  InMemoryGroupRosterStore rosters;
  PeerDisplayResolver labels;
  messaging::InboxController inbox;
  messaging::RelayReceivePipeline receive;
  messaging::ChatSyncWorkflow sync;
};

/**
 * A tail sync's page, asked of a peer that holds the request unanswered: the page's client on the mesh's ports and the
 * app's workers, as a product has them.
 */
class PageUnderAStopTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    AppRuntime::Initialize(AppRuntimeConfig{});
    data_ = std::make_unique<HistoryHarness>("stop");
    auto a = MakePumpedHost();
    ASSERT_TRUE(static_cast<bool>(a)) << a.error().message;
    a_ = std::make_unique<PumpedHost>(std::move(*a));
    auto b = MakePumpedHost();
    ASSERT_TRUE(static_cast<bool>(b)) << b.error().message;
    b_ = std::make_unique<PumpedHost>(std::move(*b));

    std::future<void> taken = taken_.get_future();
    server_ = std::make_unique<peer_rpc::PeerRpcServer>(peer_rpc::PeerRpcServer::Options{
        .inbound_policy = AmpChatHistoryTransport::InboundPolicy(),
        .handler = [this](std::vector<std::vector<uint8_t>>, const std::string&,
                          std::shared_ptr<peer_rpc::PeerRpcReply> reply) {
          held_ = std::move(reply); // asked once: a second page would be a fault, and set_value would say so
          taken_.set_value();
        }});
    ASSERT_TRUE(server_->Attach(b_->ports->Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy())));
    ASSERT_TRUE(static_cast<bool>(a_->host->RegisterEndpoint(b_->peer_id, b_->listen_ma)));

    pages_ = std::make_shared<AmpChatHistoryTransport>(
        a_->ports->Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy()), *data_->store, *data_->identity,
        *data_->psk_store, keys_resolver_,
        [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); });
    pages_->SetLocalPeerIdForTest(a_->peer_id);
    peer_rpc::PeerTargets targets = peer_rpc::PeerTargets::Itself(peer_rpc::PeerReach::Full);
    targets.peer_ids_of = [this](const std::string&) { return std::vector<std::string>{b_->peer_id}; };
    pages_->SetTargets(std::move(targets));
    pages_->Start();

    profile_ = std::make_unique<OpenProfile>(*data_, relay_, pages_);
    profile_->sync.TailSyncAsync(data_->thread.id, [this](Roe<messaging::ChatSyncResult>) { told_.fetch_add(1); });
    ASSERT_EQ(taken.wait_for(std::chrono::seconds(30)), std::future_status::ready) << "the page was never asked";
    ASSERT_EQ(told_.load(), 0);
    ASSERT_EQ(relay_->asked.load(), 0);
  }

  void TearDown() override {
    profile_.reset();
    if (pages_) {
      pages_->Stop();
      pages_.reset();
    }
    if (server_) {
      server_->Stop();
      server_.reset();
    }
    held_.reset();
    if (b_) {
      b_->Stop();
      b_.reset();
    }
    if (a_ && !a_stopped_) {
      a_->Stop();
    }
    a_.reset();
    data_.reset();
    AppRuntime::Shutdown();
  }

  void StopTheNode() {
    a_->Stop();
    a_stopped_ = true;
  }

  PeerSigningKeyStore keys_;
  PeerSigningKeyResolver keys_resolver_{keys_};
  std::shared_ptr<CountingHistoryRelay> relay_ = std::make_shared<CountingHistoryRelay>();
  std::unique_ptr<HistoryHarness> data_;
  std::unique_ptr<PumpedHost> a_;
  std::unique_ptr<PumpedHost> b_;
  std::unique_ptr<peer_rpc::PeerRpcServer> server_;
  std::shared_ptr<peer_rpc::PeerRpcReply> held_;
  std::promise<void> taken_;
  std::shared_ptr<AmpChatHistoryTransport> pages_;
  std::unique_ptr<OpenProfile> profile_;
  std::atomic<int> told_{0};
  bool a_stopped_ = false;
};

// The node stops and the profile stays: the sync goes on to the relay and ends, once.
TEST_F(PageUnderAStopTest, GoesOnToTheRelay) {
  StopTheNode();
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI(std::chrono::seconds(30)));
  EXPECT_EQ(relay_->asked.load(), 1);
  EXPECT_EQ(told_.load(), 1);
}

// The profile closes first (the runtime's gate, then what it held), the node after it: the answer reaches nothing of
// the profile, and no relay is asked.
TEST_F(PageUnderAStopTest, ReachesNothingOfAProfileThatClosed) {
  ASSERT_TRUE(AppRuntime::QuiesceForTeardown(std::chrono::seconds(30)));
  profile_.reset();
  StopTheNode();
  AppRuntime::ReopenAfterTeardown();
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI(std::chrono::seconds(30)));
  EXPECT_EQ(relay_->asked.load(), 0);
  EXPECT_EQ(told_.load(), 0);
}

/** Two people's devices, each its node and its profile's own keys as a product has them, on the mesh's ports. */
class HistoryBetweenTwoTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    AppRuntime::Initialize(AppRuntimeConfig{});
    for (Side* side : {&us_, &them_}) {
      side->data = std::make_unique<HistoryHarness>(side == &us_ ? "us" : "them");
      auto node = MakePumpedHost(side->data->DeviceKeys());
      ASSERT_TRUE(static_cast<bool>(node)) << node.error().message;
      side->node = std::make_unique<PumpedHost>(std::move(*node));
    }
    us_.data->ChatWith(them_.Account());
    them_.data->ChatWith(us_.Account());
    ASSERT_TRUE(static_cast<bool>(us_.node->host->RegisterEndpoint(them_.node->peer_id, them_.node->listen_ma)));
    for (Side* side : {&us_, &them_}) {
      const Side& other = side == &us_ ? them_ : us_;
      PeerSigningKeyRecord key;
      key.signing_public_key_b64 =
          test::TypedSigningB64(Base64Decode(other.data->identity->Get()->account_signing_public_key_b64).value());
      key.source = "test";
      side->keys.Put("account", other.Account(), key);
      side->history = std::make_shared<AmpChatHistoryTransport>(
          side->node->ports->Port(kChatHistoryProtocolId, AmpChatHistoryTransport::OpenPolicy()), *side->data->store,
          *side->data->identity, *side->data->psk_store, side->resolver,
          [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); });
      peer_rpc::PeerTargets targets = peer_rpc::PeerTargets::Itself(peer_rpc::PeerReach::Full);
      targets.peer_ids_of = [card = other.data->Card()](const std::string&) { // the devices of the kept card
        std::vector<std::string> peer_ids;
        for (const AccountCardDevice& device : card.devices) {
          peer_ids.push_back(device.peer_id);
        }
        return peer_ids;
      };
      side->history->SetTargets(std::move(targets));
      side->history->Start();
    }
    profile_ =
        std::make_unique<OpenProfile>(*us_.data, std::make_shared<MockRelayClient>(), us_.history,
                                      [account = them_.Account(), card = them_.data->Card()](const std::string& asked) {
                                        return asked == account ? std::optional<AccountCard>(card) : std::nullopt;
                                      });
  }

  void TearDown() override {
    profile_.reset();
    for (Side* side : {&us_, &them_}) {
      if (side->history) {
        side->history->Stop();
        side->history.reset();
      }
    }
    for (Side* side : {&us_, &them_}) {
      if (side->node) {
        side->node->Stop();
        side->node.reset();
      }
      side->data.reset();
    }
    AppRuntime::Shutdown();
  }

  struct Side {
    std::string Account() const { return data->identity->Get()->account_id; }
    std::unique_ptr<HistoryHarness> data;
    std::unique_ptr<PumpedHost> node;
    PeerSigningKeyStore keys;
    PeerSigningKeyResolver resolver{keys};
    std::shared_ptr<AmpChatHistoryTransport> history;
  };
  Side us_;
  Side them_;
  std::unique_ptr<OpenProfile> profile_;
};

// The device that signed a page's messages is the one at the other end of the link, by the PeerId of its own key on
// both: its word ends the gap that a message of its that failed leaves.
TEST_F(HistoryBetweenTwoTest, TheDeviceAtTheOtherEndOfTheLinkIsTheOneThatSigned) {
  them_.data->SeedOutbound(1, "one");
  them_.data->SeedOutbound(2, "two", MessageDelivery::Failed);
  them_.data->SeedOutbound(3, "three");
  const auto synced = profile_->sync.TailSync(us_.data->thread.id);
  ASSERT_TRUE(synced) << synced.error().message;
  EXPECT_EQ(synced->ingested, 2u);
  EXPECT_TRUE(synced->empty_gap_closed);
  const PeerSyncState state = us_.data->store->GetPeerSyncState(us_.data->thread.id, 1).value();
  EXPECT_EQ(state.contiguous_peer_seq, 3u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
}

// The wire as released peers see it: chat history and chat blobs, each its protocol id and the policy its port opens
// with, and the policy a peer's request channel is bound with (kept open for the reply).
TEST_F(AmpChatHistoryTransportTest, HistoryAndBlobsOpenAndServeTheirProtocolsWithTheReleasedPolicies) {
  RecordingPorts ports(*mesh_->runtime_b);
  responder_history_->Stop(); // B's history is the attached transports' now
  PeerTransports transports(*data_->store, *data_->identity, keys_resolver_, *data_->psk_store);
  transports.Attach(ports, {}, [](std::function<void()> task) { task(); });
  ASSERT_TRUE(transports.Attached());
  ASSERT_EQ(ports.made.size(), 2u);
  using pp::amp::AmpChannelLimits;
  using pp::amp::ChannelClass;
  EXPECT_EQ(ports.made[0].first, "/pp/blob/1.0.0");
  ExpectPolicy(ports.made[0].second, ChannelClass::Bulk, true, AmpChannelLimits::kMaxBulkFrameBytes,
               std::chrono::milliseconds(15000));
  EXPECT_EQ(ports.made[1].first, "/pp/rpc/history/1.0.0");
  ExpectPolicy(ports.made[1].second, ChannelClass::Control, true, AmpChannelLimits::kMaxChatStreamJsonBytes,
               std::chrono::milliseconds(8000));
  ExpectPolicy(AmpChatBlobTransport::InboundPolicy(), ChannelClass::Bulk, false, AmpChannelLimits::kMaxBulkFrameBytes,
               std::chrono::milliseconds(15000));
  ExpectPolicy(AmpChatHistoryTransport::InboundPolicy(), ChannelClass::Control, false,
               AmpChannelLimits::kMaxChatStreamJsonBytes, std::chrono::milliseconds(8000));

  // And B answers A's fetch through it, as before.
  data_->SeedOutbound(1, "alpha");
  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = "account:requester";
  request.peer_identity_kind = "account";
  request.peer_identity_value = data_->identity->Get()->account_id;
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.limit = 10;
  request.order = "asc";
  Roe<ChatHistoryResponse> response = Error("not asked");
  {
    test::PumpInBackground pump([this] { mesh_->PumpBoth(); });
    response = client_history_->FetchChatHistory(request);
  }
  ASSERT_TRUE(response) << response.error().message;
  EXPECT_EQ(response->messages.size(), 1u);
  transports.Detach();
}

} // namespace
} // namespace pp::net_binding
