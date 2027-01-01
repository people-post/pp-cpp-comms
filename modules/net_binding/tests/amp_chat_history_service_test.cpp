#include "core/people/PeerSigningKeyStore.h"
#include "core/people/CardKeys.h"
#include "net_binding/AmpChatHistoryTransport.h"
#include "net_binding/AmpChatBlobTransport.h"
#include "net_binding/PeerTransports.h"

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

#include <chrono>
#include <functional>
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

    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = identity->Get()->account_id; // the requester signs as this account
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

  void SeedOutbound(uint64_t seq, const std::string& text) {
    ThreadMessage message;
    message.id = "out-" + std::to_string(seq);
    message.thread_id = thread.id;
    message.sender_contact_id = kLocalSelfContactId;
    message.text = text;
    message.timestamp = static_cast<int64_t>(seq);
    message.delivery = MessageDelivery::Relayed;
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
