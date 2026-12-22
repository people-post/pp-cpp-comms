#include "messaging/hub/PeerTransports.h"
#include "messaging/hub/tests/QuietPeerPorts.h"

#include "messaging/attachments/AmpChatBlobTransport.h"
#include "messaging/attachments/AttachmentClient.h"
#include "messaging/attachments/AttachmentFetch.h"
#include "messaging/attachments/OutgoingAttachmentStore.h"
#include "messaging/hub/AmpChatHistoryTransport.h"

#include "conversation/testing/InMemoryConversationStore.h"
#include "core/crypto/AttachmentContentHash.h"
#include "core/crypto/CryptoConstants.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/ContactTypes.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "common/Logger.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

/** The blob transport's log lines (handlers cannot be taken off a logger: one for the process, emptied per test). */
class KeyReportCapture : public logging::Handler {
public:
  static KeyReportCapture& Start() {
    static const std::shared_ptr<KeyReportCapture> capture = [] {
      auto made = std::make_shared<KeyReportCapture>();
      logging::getLogger("AmpChatBlobTransport").addHandler(made);
      return made;
    }();
    capture->Clear();
    return *capture;
  }
  void emit(logging::Level, const std::string&, const std::string& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.push_back(message);
  }
  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.clear();
  }
  bool Has(const std::string& needle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(lines_.begin(), lines_.end(),
                       [&](const std::string& line) { return line.find(needle) != std::string::npos; });
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::string> lines_;
};

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0x50 + i);
  }
  return dek;
}

/** The value `start` hands its callback, wherever that runs; a failure if none comes within the bound. */
template <typename T>
Roe<T> Await(const std::function<void(std::function<void(Roe<T>)>)>& start) {
  auto promise = std::make_shared<std::promise<Roe<T>>>();
  auto future = promise->get_future();
  start([promise](Roe<T> value) {
    try {
      promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
    return Error("no answer");
  }
  return future.get();
}

bool SaysDetached(const Error& error) {
  return error.message.find("detached") != std::string::npos;
}

/**
 * Messaging's transports on a node that reaches no one, over a profile in memory with one direct E2E chat. A job that
 * started with a transport keeps what it was handed; the mesh's Detach meanwhile must leave it something that answers.
 */
class PeerTransportsDetachTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / ("pp_peer_transports_detach_" + util::GenerateUuid());
    std::filesystem::create_directories(dir_);
    identity_ = std::make_unique<IdentityStore>(dir_.string(), "test");
    ASSERT_TRUE(identity_->SetDek(TestDek()));
    ASSERT_TRUE(store_.SetDek(TestDek()));
    ASSERT_TRUE(identity_->LoadOrCreate());
    LocalIdentity updated = *identity_->Get();
    updated.registered = true;
    ASSERT_TRUE(identity_->Update(updated));

    contacts_ = std::make_unique<ContactsStore>(dir_.string());
    Contact peer;
    peer.id = "contact-peer";
    peer.remote.ids.push_back(mesh::ContactId{.kind = mesh::ContactIdKind::Account, .value = "account:peer"});
    peer.local.display_name = "Peer";
    SyncContactMirrors(peer);
    ASSERT_TRUE(contacts_->Upsert(peer));

    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = "account:peer";
    target.channel = ThreadChannel::E2e;
    auto created = store_.FindOrCreateDirectThread(target, "contact-peer", "Peer");
    ASSERT_TRUE(created) << created.error().message;
    thread_ = *created;

    transports_ = std::make_unique<PeerTransports>(store_, *identity_, keys_resolver_, psk_store_);
    transports_->Attach(node_, {}, [](std::function<void()> task) { task(); });
    ASSERT_TRUE(transports_->Attached());
  }

  void TearDown() override {
    transports_.reset();
    contacts_.reset();
    identity_.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  ChatBlobRequest PeerRequest(const ChatBlobOp op) const {
    ChatBlobRequest request;
    request.op = op;
    request.requester_identity_kind = "account";
    request.requester_identity_value = identity_->Get()->account_id;
    request.peer_identity_kind = "account";
    request.peer_identity_value = "account:peer";
    request.content_hash_hex = std::string(kAttachmentContentHashSize * 2, 'a');
    request.channel = ThreadChannel::E2e;
    return request;
  }

  std::filesystem::path dir_;
  InMemoryConversationStore store_;
  InMemoryPeerSessions psk_store_{store_};
  PeerSigningKeyStore keys_;
  PeerSigningKeyResolver keys_resolver_{keys_};
  std::unique_ptr<IdentityStore> identity_;
  std::unique_ptr<ContactsStore> contacts_;
  Thread thread_;
  QuietPeerPorts node_;
  std::unique_ptr<PeerTransports> transports_;
};

// A download copies the peer client into its job when it starts (AttachmentFetchWorkflow's context). The mesh detaching
// while the job runs leaves the job a client that answers "detached" at once: the download goes on down its ladder.
TEST_F(PeerTransportsDetachTest, AStartedDownloadHoldingThePeerClientAcrossADetachIsAnsweredDetached) {
  AttachmentFetchContext context; // as RunJobAsync fills it when the job starts
  context.thread_id = thread_.id;
  context.store = &store_;
  context.contacts = contacts_.get();
  context.identity = identity_.get();
  context.peer_client = transports_->BlobClient();
  context.run_peer_answer_inline_for_test = true;
  ASSERT_TRUE(context.peer_client);

  transports_->Detach();

  ContentRef fields;
  fields.content_hash = std::vector<uint8_t>(kAttachmentContentHashSize, 0x07);
  fields.byte_length = 1000;
  auto fetched = Await<std::vector<uint8_t>>([&](auto done) { FetchAttachmentCiphertextAsync(fields, context, done); });
  EXPECT_FALSE(fetched) << "no peer answered, and the reference names no other place";

  auto asked = Await<std::vector<uint8_t>>(
      [&](auto done) { context.peer_client->FetchChatBlobAsync(PeerRequest(ChatBlobOp::Fetch), done); });
  ASSERT_FALSE(asked);
  EXPECT_TRUE(SaysDetached(asked.error())) << asked.error().message;
  EXPECT_FALSE(context.peer_client->IsPeerReachable("account:peer"));
}

// An upload is handed the peer client with its options and runs on the upload lane. The mesh detaching once its bytes
// are staged (before the direct push) leaves the push a client that refuses at once: the upload goes to the server.
TEST_F(PeerTransportsDetachTest, AnUploadHoldingThePeerClientAcrossADetachGoesToTheServer) {
  OutgoingAttachmentStore outgoing(dir_.string(), "profile-1");
  auto blob = std::make_shared<MockBlobClient>();
  ChatAttachmentUploadOptions options;
  options.peer_client = transports_->BlobClient();
  options.contacts = contacts_.get();
  options.thread = thread_;
  options.thread_id = thread_.id;
  options.outgoing = &outgoing;
  options.dek = TestDek();
  options.on_staged = [this](const OutgoingAttachmentRecord&) { transports_->Detach(); };

  const std::vector<uint8_t> bytes(1000, 0x42);
  auto sent = Await<ContentRef>(
      [&](auto done) { UploadChatAttachmentAsync(blob, *identity_, bytes, "doc.pdf", "", std::move(options), done); });
  ASSERT_TRUE(sent) << sent.error().message;
  EXPECT_FALSE(sent->url.empty()) << "delivered by the server";
}

// The history client a sync holds answers "detached" once the transports detached, without its port.
TEST_F(PeerTransportsDetachTest, AHistoryClientHeldAcrossADetachIsAnsweredDetached) {
  auto history = transports_->History();
  ASSERT_TRUE(history);
  transports_->Detach();

  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = identity_->Get()->account_id;
  request.peer_identity_kind = "account";
  request.peer_identity_value = "account:peer";
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.limit = 10;
  request.order = "asc";
  auto answered = Await<ChatHistoryResponse>([&](auto done) { history->FetchChatHistoryAsync(request, done); });
  ASSERT_FALSE(answered);
  EXPECT_TRUE(SaysDetached(answered.error())) << answered.error().message;
  EXPECT_FALSE(history->IsPeerReachable("account:peer"));
}

// A stopped blob transport is an empty shell: it holds no profile key, keeps none handed to it (wiped and reported, not
// refused), and every call answers "detached".
TEST_F(PeerTransportsDetachTest, AStoppedBlobTransportKeepsNoKeyAndRefusesEveryCall) {
  AmpChatBlobTransport blob(node_.Port(kChatBlobProtocolId, AmpChatBlobTransport::OpenPolicy()), store_, *identity_,
                            keys_resolver_, [](std::function<void()> task) { task(); });
  blob.Start();
  ASSERT_TRUE(blob.SetDek(TestDek()));
  ASSERT_TRUE(blob.HoldsDekForTest());

  blob.Stop();
  EXPECT_FALSE(blob.HoldsDekForTest()) << "the stop let go of the profile key";
  auto& capture = KeyReportCapture::Start();
  EXPECT_TRUE(blob.SetDek(TestDek())) << "a key handed to a shell is not refused (a refusal locks the profile)";
  EXPECT_FALSE(blob.HoldsDekForTest()) << "it is wiped, not kept";
  EXPECT_TRUE(capture.Has("a stopped transport was handed the profile key")) << "and the missed unregister is reported";

  auto pushed = Await<void>(
      [&](auto done) { blob.PushChatBlobAsync(PeerRequest(ChatBlobOp::Push), std::vector<uint8_t>(16, 1), done); });
  ASSERT_FALSE(pushed);
  EXPECT_TRUE(SaysDetached(pushed.error())) << pushed.error().message;
  auto fetched =
      Await<std::vector<uint8_t>>([&](auto done) { blob.FetchChatBlobAsync(PeerRequest(ChatBlobOp::Fetch), done); });
  ASSERT_FALSE(fetched);
  EXPECT_TRUE(SaysDetached(fetched.error())) << fetched.error().message;
}

// The transports' blob service the hub registers for the profile key: held across a Detach, it holds no key after it.
TEST_F(PeerTransportsDetachTest, TheBlobServiceHeldAcrossADetachHoldsNoKey) {
  auto service = transports_->BlobService();
  ASSERT_TRUE(service);
  ASSERT_TRUE(service->SetDek(TestDek()));
  transports_->Detach();
  EXPECT_TRUE(service->SetDek(TestDek()));
  auto blob = std::dynamic_pointer_cast<AmpChatBlobTransport>(service);
  ASSERT_TRUE(blob);
  EXPECT_FALSE(blob->HoldsDekForTest());
}

} // namespace
} // namespace pp::messaging
