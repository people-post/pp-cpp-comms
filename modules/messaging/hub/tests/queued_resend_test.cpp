// A message of ours sent again as itself — after a restart (what was still queued) or by a tap on its red mark.
// The same message id, its copy sealed again in the device pair as a first send seals it: the recipient keeps it once
// (its receive pipeline drops an id it holds), and gets it when the first copy never arrived.
#include "pricing/testing/FirstContactRows.h"
#include "messaging/hub/HubGroupMembershipMessaging.h"
#include "messaging/hub/QueuedResend.h"
#include "conversation/GroupInviteGate.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/hub/StrangerHold.h"
#include "delivery/DeliveryNotice.h"
#include "delivery/OurNodeRelays.h"
#include "delivery/RelaySendCoordinator.h"

#include "common/runtime/AppRuntime.h"
#include "core/error/AppError.h"
#include "core/net/AccountKeyResolver.h"
#include "core/people/DirectoryShadowCache.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "delivery/testing/InMemoryDeliveryStores.h"
#include "core/people/RelayGrantSigner.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "conversation/GroupRosterSync.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "pricing/InitiationBillingStore.h"
#include "core/people/PeerCards.h"
#include "core/people/PeerKemKeyStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/testing/InMemoryPeerCards.h"

#include "common/Utilities.h"
#include "delivery/types/RelayStreamKey.h"
#include "delivery/types/ReactionTypes.h"
#include "core/directory/DirectoryCodecs.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/OutboundMessage.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/people/CardKeys.h"
#include "messaging/CopyAsk.h"
#include "messaging/GroupE2ePayloadCodec.h"
#include "messaging/RelayReceivePipeline.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "messaging/testing/TestAccount.h"

#include <gtest/gtest.h>

#include <chrono>
#include <iostream>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

ByteVector TestDek(const uint8_t seed) {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(seed + i);
  }
  return dek;
}

/** One device: its account, stores and receive pipeline. */
struct Side {
  explicit Side(const uint8_t seed, std::optional<test::TestAccount> account = std::nullopt) {
    keys = account ? std::move(*account) : test::TestAccount::Make();
    store = std::make_unique<InMemoryConversationStore>();
    EXPECT_TRUE(store->SetDek(TestDek(seed)) && store->ListThreads());
    roster = std::make_unique<InMemoryGroupRosterStore>(*store);
    psk = std::make_unique<InMemoryPeerSessions>(*store);
    EXPECT_TRUE(psk->SetDek(TestDek(seed)));
    pipeline = std::make_unique<RelayReceivePipeline>(
        *store,
        [this](const std::string& account) -> std::optional<AccountCard> {
          auto found = cards.find(account);
          return found == cards.end() ? std::nullopt : std::optional<AccountCard>(found->second);
        },
        *psk, test::ReceiveKeysOf(keys), *roster);
  }
  ~Side() {
    pipeline.reset();
    psk.reset();
    roster.reset();
    store.reset();
  }

  void Know(const Side& peer) { cards[peer.keys.account_id] = peer.keys.DeviceCard(); }

  Thread PublicChatWith(const Side& peer) {
    DirectChatTarget target;
    target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
    target.peer_identity_value = peer.keys.account_id;
    target.channel = ThreadChannel::E2ePublic;
    auto thread = store->FindOrCreateDirectThread(target, "", "peer");
    EXPECT_TRUE(thread);
    return *thread;
  }

  /** Our message to `peer`, stored as the composer stores it (pending). */
  ThreadMessage Store(const Thread& thread, const std::string& text) {
    auto appended = AppendOutboundMessage(
        *store, *store,
        NewOutboundMessage(thread.id, text, SendRelayOptions{}, util::GenerateUuid(), util::NowUnixMs()));
    EXPECT_TRUE(appended);
    return *appended;
  }

  /**
   * The stored row `message` as it goes to `peer`'s device: sealed in the device pair (numbered there now) and signed,
   * as MeshDeliveryOrchestrator::DispatchDirect builds it — with ResendStoredMessage's options when `resend`.
   */
  RelayEnvelope Seal(const ThreadMessage& message, const Side& peer, const bool resend) {
    SendRelayOptions options;
    if (resend) {
      options = copy_ask::ResendOptions(message); // wakes nobody
    }
    const AccountCardDevice device = peer.keys.device.Entry();
    const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(peer.keys.account_id, device.peer_id);
    auto copy = SealPairCopy(message, keys.account_id, options, *psk, pair,
                             RawKemPublicKey(device.kem_public_key_b64, "the device KEM key").value());
    EXPECT_TRUE(copy) << copy.error().message;
    RelayEnvelope envelope = BuildDirectEnvelope(
        message, options, EnvelopeSender{keys.account_id, keys.device.peer_id, std::nullopt}, ThreadChannel::E2ePublic,
        "account:" + peer.keys.account_id, {DeviceCopy(device.peer_id, std::move(*copy))}, NextRelayOrderKey());
    test::SignEnvelopeAs(keys, envelope);
    return envelope;
  }

  RelayReceiveOutcome Receive(const RelayEnvelope& envelope) {
    return pipeline->ProcessEnvelope(envelope, keys.account_id);
  }

  /** How many rows with `id` the chat with `peer` holds. */
  size_t Rows(const Side& peer, const std::string& id) {
    DirectChatTarget target;
    target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
    target.peer_identity_value = peer.keys.account_id;
    target.channel = ThreadChannel::E2ePublic;
    auto thread = store->FindDirectThread(target);
    if (!thread || !*thread) {
      return 0;
    }
    auto rows = store->GetMessagesPage((*thread)->id, std::nullopt, 1000);
    size_t count = 0;
    for (const ThreadMessage& row : rows ? *rows : std::vector<ThreadMessage>{}) {
      count += row.id == id ? 1 : 0;
    }
    return count;
  }

  test::TestAccount keys;
  std::map<std::string, AccountCard> cards;
  std::unique_ptr<InMemoryConversationStore> store;
  std::unique_ptr<InMemoryGroupRosterStore> roster;
  std::unique_ptr<InMemoryPeerSessions> psk;
  std::unique_ptr<RelayReceivePipeline> pipeline;
};

class QueuedResendTest : public ::testing::Test {
protected:
  void SetUp() override {
    EnsureSodiumInit();
    alice_ = std::make_unique<Side>(0x10);
    bob_ = std::make_unique<Side>(0x40);
    alice_->Know(*bob_);
    bob_->Know(*alice_);
  }

  std::unique_ptr<Side> alice_;
  std::unique_ptr<Side> bob_;
};

// The relay took the first copy but its answer never reached us (the app was suspended): the message stayed queued, and
// after the restart it goes again as itself. Bob keeps it once; what Alice sends next is read as usual.
TEST_F(QueuedResendTest, AMessageSentAgainAsItselfIsKeptOnceByTheRecipient) {
  const Thread chat = alice_->PublicChatWith(*bob_);
  const ThreadMessage photo = alice_->Store(chat, "photo.jpg");
  const RelayReceiveOutcome first = bob_->Receive(alice_->Seal(photo, *bob_, false));
  ASSERT_TRUE(first.persisted);

  const RelayReceiveOutcome again = bob_->Receive(alice_->Seal(photo, *bob_, true));
  EXPECT_FALSE(again.persisted) << "the same message id: not kept twice";
  EXPECT_EQ(again.decision, IngestDecision::BenignDuplicate);
  EXPECT_FALSE(again.receive_failure) << "nothing went wrong on Bob's side";
  // The very same envelope twice (a relay retry that went through twice) as well.
  const RelayEnvelope same = alice_->Seal(photo, *bob_, true);
  EXPECT_FALSE(bob_->Receive(same).persisted);
  EXPECT_FALSE(bob_->Receive(same).persisted);
  EXPECT_EQ(bob_->Rows(*alice_, photo.id), 1u);

  const ThreadMessage next = alice_->Store(chat, "and this");
  EXPECT_TRUE(bob_->Receive(alice_->Seal(next, *bob_, false)).persisted)
      << "the numbers the dropped copies used leave no hole that stops the chat";
  EXPECT_EQ(bob_->Rows(*alice_, next.id), 1u);
}

// The first copy never reached the relay (refused, the app stopped): the copy sent again after the restart is read.
TEST_F(QueuedResendTest, AFirstCopyThatNeverArrivedIsReadFromTheOneSentAgain) {
  const Thread chat = alice_->PublicChatWith(*bob_);
  const ThreadMessage text = alice_->Store(chat, "hello");
  (void)alice_->Seal(text, *bob_, false); // lost on the way
  const RelayReceiveOutcome again = bob_->Receive(alice_->Seal(text, *bob_, true));
  ASSERT_TRUE(again.persisted);
  ASSERT_TRUE(again.persisted_message);
  EXPECT_EQ(again.persisted_message->id, text.id);
  EXPECT_EQ(again.persisted_message->text, "hello");
  EXPECT_EQ(bob_->Rows(*alice_, text.id), 1u);
  EXPECT_TRUE(bob_->Receive(alice_->Seal(alice_->Store(chat, "next"), *bob_, false)).persisted);
}

// The copy dropped by its id is no new message for the recipient — nothing is stored, so the receive paths
// (MeshDeliveryOrchestrator: OnInboundMessagePersisted, the inbound and background notices) raise no unread count and
// no notice: each of them runs only for a persisted outcome.
TEST_F(QueuedResendTest, TheCopyDroppedByItsIdIsNoNewMessageForTheRecipient) {
  const Thread chat = alice_->PublicChatWith(*bob_);
  const ThreadMessage text = alice_->Store(chat, "hi");
  ASSERT_TRUE(bob_->Receive(alice_->Seal(text, *bob_, false)).persisted);
  const RelayReceiveOutcome again = bob_->Receive(alice_->Seal(text, *bob_, true));
  EXPECT_FALSE(again.persisted);
  EXPECT_FALSE(again.persisted_message);
  EXPECT_FALSE(again.thread_changed);
  EXPECT_FALSE(again.receive_failure);
  EXPECT_FALSE(again.missing_copy) << "no copy asked for either";
}

// The copy sent again is numbered anew in its device pair, so the number the first copy (or the dropped one) used is a
// hole on the recipient's side: the next message is accepted, but as past a gap, and the pair's contiguous count stays
// below the hole. Nothing is lost or held back; what remains is the repair.
TEST_F(QueuedResendTest, TheNumberADroppedCopyUsedStaysAHoleTheNextMessagesAreReadPastIt) {
  const Thread chat = alice_->PublicChatWith(*bob_);
  const ThreadMessage first = alice_->Store(chat, "one");
  ASSERT_TRUE(bob_->Receive(alice_->Seal(first, *bob_, false)).persisted);
  ASSERT_FALSE(bob_->Receive(alice_->Seal(first, *bob_, true)).persisted);
  const RelayReceiveOutcome next = bob_->Receive(alice_->Seal(alice_->Store(chat, "two"), *bob_, false));
  EXPECT_TRUE(next.persisted);
  EXPECT_EQ(next.decision, IngestDecision::AcceptGap) << "past the hole the dropped copy left";
  const RelayReceiveOutcome after = bob_->Receive(alice_->Seal(alice_->Store(chat, "three"), *bob_, false));
  EXPECT_TRUE(after.persisted);
  EXPECT_EQ(after.decision, IngestDecision::AcceptGap) << "the hole is not closed by later messages";
}

ThreadMessage Ours(const std::string& id, const MessageDelivery delivery, const int64_t at,
                   const ChatContentType type = ChatContentType::Text) {
  ThreadMessage message;
  message.id = id;
  message.sender_contact_id = kLocalSelfContactId;
  message.content_type = type;
  message.text = id;
  message.timestamp = at;
  message.delivery = delivery;
  message.relay_visible = true;
  return message;
}

TEST(QueuedResendRulesTest, WhatIsSentAgainAsItself) {
  Thread public_chat;
  public_chat.kind = ThreadKind::Direct;
  public_chat.channel = ThreadChannel::E2ePublic;
  Thread private_chat = public_chat;
  private_chat.channel = ThreadChannel::E2e;
  Thread group;
  group.kind = ThreadKind::Group;
  group.group_id = "g1";
  Thread ai;
  ai.kind = ThreadKind::Ai;

  EXPECT_TRUE(StoredResendAllowed(public_chat, Ours("m", MessageDelivery::Failed, 1)));
  for (const ChatContentType type :
       {ChatContentType::Attachment, ChatContentType::ContactCard, ChatContentType::CryptoTx}) {
    EXPECT_TRUE(StoredResendAllowed(public_chat, Ours("m", MessageDelivery::Failed, 1, type)));
    EXPECT_TRUE(StoredResendAllowed(group, Ours("m", MessageDelivery::Pending, 1, type)));
  }
  EXPECT_FALSE(StoredResendAllowed(private_chat, Ours("m", MessageDelivery::Failed, 1))) << "strict numbering";
  EXPECT_FALSE(StoredResendAllowed(ai, Ours("m", MessageDelivery::Failed, 1)));
  EXPECT_FALSE(StoredResendAllowed(public_chat, Ours("m", MessageDelivery::Pending, 1, ChatContentType::System)));
  EXPECT_FALSE(StoredResendAllowed(public_chat, Ours("m", MessageDelivery::Pending, 1, ChatContentType::Annotation)));
  ThreadMessage theirs = Ours("m", MessageDelivery::Relayed, 1);
  theirs.sender_contact_id = "account:bob";
  EXPECT_FALSE(StoredResendAllowed(public_chat, theirs));
  ThreadMessage siblings = Ours("m", MessageDelivery::Pending, 1);
  siblings.sender_device = "QmOtherDeviceOfOurs";
  EXPECT_FALSE(StoredResendAllowed(public_chat, siblings)) << "our other device's to send";
  ThreadMessage local = Ours("m", MessageDelivery::Pending, 1);
  local.relay_visible = false;
  EXPECT_FALSE(StoredResendAllowed(public_chat, local));
}

/** A Fact of ours on the stream: a group's event in the 1:1 chat it travels in (no line there). */
ThreadMessage OurFact(const std::string& id, const MessageDelivery delivery, const int64_t at,
                      const std::string& type = "member_left", const bool stored_short = false) {
  ThreadMessage message = Ours(id, delivery, at, ChatContentType::System);
  message.sender_contact_id = "account:us"; // as a membership event's row names its sender: our account
  message.payload_json = std::string(R"({"control_type":")") + type + R"(","detail":"{}")" +
                         (stored_short ? R"(,"stored_short":true)" : "") + "}";
  return message;
}

TEST(QueuedResendRulesTest, AFactOfOursIsSentAgainAsItselfTooButNotARowThatKeptLess) {
  Thread public_chat;
  public_chat.kind = ThreadKind::Direct;
  public_chat.channel = ThreadChannel::E2ePublic;
  Thread private_chat = public_chat;
  private_chat.channel = ThreadChannel::E2e;
  EXPECT_TRUE(StoredFactResendAllowed(public_chat, OurFact("f", MessageDelivery::Pending, 1), "account:us"));
  EXPECT_TRUE(
      StoredFactResendAllowed(public_chat, OurFact("f", MessageDelivery::Pending, 1, "group_invite"), "account:us"));
  EXPECT_FALSE(StoredFactResendAllowed(public_chat, OurFact("f", MessageDelivery::Pending, 1), "account:them"))
      << "not ours";
  EXPECT_FALSE(StoredFactResendAllowed(public_chat, OurFact("f", MessageDelivery::Pending, 1, "member_joined", true),
                                       "account:us"))
      << "its row keeps the cards as cards: less than was sent";
  EXPECT_FALSE(
      StoredFactResendAllowed(public_chat, OurFact("f", MessageDelivery::Pending, 1, "call_invite"), "account:us"))
      << "a Signal: fresh or lost";
  EXPECT_FALSE(
      StoredFactResendAllowed(public_chat, OurFact("f", MessageDelivery::Pending, 1, "send_failure"), "account:us"))
      << "a Local line is never sent";
  EXPECT_FALSE(StoredFactResendAllowed(private_chat, OurFact("f", MessageDelivery::Pending, 1), "account:us"))
      << "strict numbering";
}

// After a restart: what was still queued goes again (once), what has waited too long is given up, and nothing else is
// touched — a row the old app marked failed stays as it is (no migration).
TEST(QueuedResendRulesTest, AfterARestartTheQueuedRowsGoAgainOnce) {
  InMemoryConversationStore store;
  ASSERT_TRUE(store.SetDek(TestDek(1)));
  Thread chat;
  chat.id = "t1";
  chat.kind = ThreadKind::Direct;
  chat.channel = ThreadChannel::E2ePublic;
  chat.peer_identity_kind = "account";
  chat.peer_identity_value = "account:bob";
  ASSERT_TRUE(store.UpsertThread(chat));
  Thread secret = chat;
  secret.id = "t2";
  secret.channel = ThreadChannel::E2e;
  ASSERT_TRUE(store.UpsertThread(secret));
  const int64_t now = 10LL * 24 * 60 * 60 * 1000;
  auto add = [&store](const std::string& thread_id, ThreadMessage message) {
    message.thread_id = thread_id;
    ASSERT_TRUE(store.AppendMessage(message));
  };
  add("t1", Ours("queued", MessageDelivery::Pending, now - 60'000, ChatContentType::Attachment));
  add("t1", Ours("queued-text", MessageDelivery::Pending, now - 1000));
  add("t1", Ours("old", MessageDelivery::Pending, now - kResumeQueuedMaxAgeMs - 1));
  add("t1", Ours("failed-before", MessageDelivery::Failed, now - 60'000));
  add("t1", Ours("delivered", MessageDelivery::Relayed, now - 60'000));
  add("t1", Ours("system", MessageDelivery::Pending, now - 60'000, ChatContentType::System));
  add("t2", Ours("private", MessageDelivery::Pending, now - 60'000));
  // A group's event in the 1:1 chat (a Fact with no line there): it must arrive, so it goes again — for its lifetime,
  // not a day.
  add("t1", OurFact("hidden-fact", MessageDelivery::Pending, now - 2 * kResumeQueuedMaxAgeMs));

  add("t1", Ours("this-process", MessageDelivery::Pending, now + 10)); // sent since the start: by its own send
  const QueuedResumePlan plan =
      PlanQueuedResume(store, now + 20, now, [](const std::string&) { return false; }, "account:us");
  EXPECT_EQ(plan.resend, (std::vector<QueuedRow>{{"t1", "hidden-fact"}, {"t1", "queued"}, {"t1", "queued-text"}}));
  EXPECT_EQ(plan.give_up, (std::vector<QueuedRow>{{"t1", "old"}}));

  // A resume while the first one's sends are on their way plans nothing again: each goes once.
  const QueuedResumePlan second = PlanQueuedResume(
      store, now + 20, now,
      [](const std::string& id) { return id == "queued" || id == "queued-text" || id == "hidden-fact"; }, "account:us");
  EXPECT_TRUE(second.resend.empty());
}

// --- ResendStoredMessage / ResumeQueuedSends on a real MeshDeliveryOrchestrator ------------------------------------

/** A relay that records each send; held, a send waits until released; `fail`, it is refused for good (400). */
class RecordingRelay final : public IRelayClient {
public:
  Roe<void> Send(const RelayEnvelope& envelope) override {
    std::unique_lock lock(mu_);
    sent_.push_back(envelope);
    entered_.notify_all();
    released_.wait(lock, [this] { return !held_; });
    if (fail_) {
      return AppError::Network(Err::Network::HttpRejected, "400");
    }
    if (refusal_) {
      return *refusal_;
    }
    return {};
  }
  /** Every send refused with `refusal` (a 429 for the stranger quota, say) until cleared. */
  void SetRefusal(std::optional<Error> refusal) {
    std::lock_guard lock(mu_);
    refusal_ = std::move(refusal);
  }
  void Hold() {
    std::lock_guard lock(mu_);
    held_ = true;
  }
  void Release() {
    std::lock_guard lock(mu_);
    held_ = false;
    released_.notify_all();
  }
  void SetFail(const bool fail) {
    std::lock_guard lock(mu_);
    fail_ = fail;
  }
  bool WaitForSends(const size_t count) {
    std::unique_lock lock(mu_);
    return entered_.wait_for(lock, std::chrono::seconds(5), [&] { return sent_.size() >= count; });
  }
  std::vector<RelayEnvelope> Sent() {
    std::lock_guard lock(mu_);
    return sent_;
  }
  size_t SentWithId(const std::string& id) {
    std::lock_guard lock(mu_);
    return static_cast<size_t>(
        std::count_if(sent_.begin(), sent_.end(), [&](const RelayEnvelope& e) { return e.message_id == id; }));
  }
  /** What the next poll hands over (once). */
  void Deliver(RelayEnvelope envelope) {
    std::lock_guard lock(mu_);
    inbox_.push_back(std::move(envelope));
  }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override {
    std::lock_guard lock(mu_);
    RelayPollResult result;
    result.messages.swap(inbox_);
    result.next_cursor = "c" + std::to_string(++polls_);
    return result;
  }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override {
    std::lock_guard lock(mu_);
    ++acks_;
    return RelayDeleteResult{};
  }
  /** How many polls were taken in and acked: a test waits on it (a drain does not wait for the poll's lanes). */
  int Acks() {
    std::lock_guard lock(mu_);
    return acks_;
  }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  /** Stream history (a gap repair asks it): always an empty answer, as a sender that holds nothing in the range. */
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    std::unique_lock lock(mu_);
    history_asks_.push_back(request);
    entered_.notify_all();
    released_.wait(lock, [this] { return !history_held_; });
    ChatHistoryResponse response;
    response.session_epoch = request.session_epoch;
    return response;
  }
  /** History asks are answered only once let go. */
  void HoldHistory(const bool held) {
    std::lock_guard lock(mu_);
    history_held_ = held;
    released_.notify_all();
  }
  bool WaitForHistoryAsks(const size_t count) {
    std::unique_lock lock(mu_);
    return entered_.wait_for(lock, std::chrono::seconds(30), [&] { return history_asks_.size() >= count; });
  }
  std::vector<ChatHistoryRequest> HistoryAsks() {
    std::lock_guard lock(mu_);
    return history_asks_;
  }

private:
  std::optional<Error> refusal_;
  std::vector<RelayEnvelope> inbox_;
  std::vector<ChatHistoryRequest> history_asks_;
  int polls_ = 0;
  int acks_ = 0;
  std::mutex mu_;
  std::condition_variable entered_;
  std::condition_variable released_;
  std::vector<RelayEnvelope> sent_;
  bool held_ = false;
  bool history_held_ = false;
  bool fail_ = false;
};

/** Alice's app as the hub builds it, minus the mesh: its stores, its identity, and the orchestrator on top. */
class StoredResendTest : public ::testing::Test {
protected:
  StoredResendTest()
      : dir_(std::filesystem::temp_directory_path() / ("pp_stored_resend_" + util::GenerateUuid())),
        identity_(dir_.string(), "test"),
        psk_(store_),
        roster_(store_),
        contacts_(dir_.string()),
        shadows_(directory_),
        labels_(contacts_, PeerDisplaySourcesFrom(shadows_)),
        inbox_(store_, contacts_, labels_, &shadows_),
        cards_(card_rows_),
        keys_(signing_, kem_, cards_, directory_) {}

  void SetUp() override {
    EnsureSodiumInit();
    std::filesystem::create_directories(dir_);
    AppRuntime::Initialize(AppRuntimeConfig{});
    ASSERT_TRUE(identity_.SetDek(TestDek(3)) && psk_.SetDek(TestDek(3)) && store_.SetDek(TestDek(3)));
    ASSERT_TRUE(identity_.LoadOrCreate());
    bob_ = test::TestAccount::Make();
    ASSERT_TRUE(keys_.AddAccountCard(bob_.DeviceCard(), util::NowUnixMs(), "test"));
    relay_ = std::make_shared<RecordingRelay>();
    mesh_ =
        std::make_unique<MeshDeliveryOrchestrator>(store_, contacts_, identity_, relay_, inbox_, keys_, psk_, roster_);
    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = bob_.account_id;
    target.channel = ThreadChannel::E2ePublic;
    auto thread = store_.FindOrCreateDirectThread(target, "", "Bob");
    ASSERT_TRUE(thread);
    chat_ = *thread;
  }

  void TearDown() override {
    relay_->Release();
    (void)AppRuntime::DrainWorkersThenUI();
    mesh_.reset();
    AppRuntime::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  /** A message of ours in `thread_id`, stored as an earlier run of the app left it. */
  void Add(const std::string& thread_id, const std::string& id, const MessageDelivery delivery,
           const int64_t age_ms = 60'000, const ChatContentType type = ChatContentType::Text) {
    ThreadMessage message = Ours(id, delivery, util::NowUnixMs() - age_ms, type);
    message.thread_id = thread_id;
    ASSERT_TRUE(store_.AppendMessage(message));
  }

  MessageDelivery Delivery(const std::string& thread_id, const std::string& id) {
    auto row = store_.GetMessage(thread_id, id);
    return row && *row ? (*row)->delivery : MessageDelivery::Local;
  }

  void Drain() { ASSERT_TRUE(AppRuntime::DrainWorkersThenUI()); }

  Thread MakeGroup(const GroupSyncState state) {
    auto thread = store_.FindOrCreateGroupThread("g1", "Group", {});
    EXPECT_TRUE(thread);
    GroupMetadata metadata;
    metadata.group_id = "g1";
    metadata.owner_identity = identity_.Get()->account_id;
    metadata.sync_state = state;
    EXPECT_TRUE(roster_.UpsertMetadata(metadata));
    for (const std::string& member : {identity_.Get()->account_id, bob_.account_id}) {
      GroupRosterMember entry;
      entry.member_identity = member;
      EXPECT_TRUE(roster_.UpsertMember("g1", entry));
    }
    return *thread;
  }

  std::filesystem::path dir_;
  InMemoryConversationStore store_;
  IdentityStore identity_;
  InMemoryPeerSessions psk_;
  InMemoryGroupRosterStore roster_;
  ContactsStore contacts_;
  MockDirectoryClient directory_;
  DirectoryShadowCache shadows_;
  PeerDisplayResolver labels_;
  InboxController inbox_;
  PeerSigningKeyStore signing_;
  PeerKemKeyStore kem_;
  InMemoryPeerCardStore card_rows_;
  PeerCards cards_;
  AccountKeyResolver keys_;
  test::TestAccount bob_;
  std::shared_ptr<RecordingRelay> relay_;
  std::unique_ptr<MeshDeliveryOrchestrator> mesh_;
  Thread chat_;
};

TEST_F(StoredResendTest, AFailedMessageGoesAgainAsItselfAndIsMarkedSent) {
  Add(chat_.id, "m1", MessageDelivery::Failed);
  auto sent = mesh_->ResendStoredMessage(chat_.id, "m1");
  ASSERT_TRUE(sent) << sent.error().message;
  EXPECT_TRUE(*sent);
  Drain();
  ASSERT_EQ(relay_->SentWithId("m1"), 1u) << "the same message id";
  EXPECT_EQ(relay_->Sent().front().recipient_account_id.value_or(""), bob_.account_id);
  EXPECT_TRUE(relay_->Sent().front().relay_wake_hint.empty()) << "a re-sent copy wakes nobody";
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Relayed);
  auto again = mesh_->ResendStoredMessage(chat_.id, "m1");
  EXPECT_FALSE(again) << "delivered: never sent again";
  EXPECT_EQ(relay_->SentWithId("m1"), 1u);
}

TEST_F(StoredResendTest, ASecondResendWhileTheFirstIsOnItsWaySendsNothing) {
  Add(chat_.id, "m1", MessageDelivery::Failed);
  relay_->Hold();
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m1"));
  ASSERT_TRUE(relay_->WaitForSends(1));
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Pending) << "queued again before it went";
  auto second = mesh_->ResendStoredMessage(chat_.id, "m1");
  ASSERT_TRUE(second);
  EXPECT_FALSE(*second) << "still under way: nothing done";
  relay_->Release();
  Drain();
  EXPECT_EQ(relay_->SentWithId("m1"), 1u);
}

TEST_F(StoredResendTest, ADispatchThatFailsAfterThePendingWriteFailsTheRowAgain) {
  DirectChatTarget nowhere;
  nowhere.peer_identity_kind = "account";
  nowhere.peer_identity_value = "not-an-account";
  nowhere.channel = ThreadChannel::E2ePublic;
  auto thread = store_.FindOrCreateDirectThread(nowhere, "", "Nobody");
  ASSERT_TRUE(thread);
  Add(thread->id, "m1", MessageDelivery::Failed);
  auto sent = mesh_->ResendStoredMessage(thread->id, "m1");
  EXPECT_FALSE(sent) << "no Account ID, no link: nothing to hand over";
  EXPECT_EQ(Delivery(thread->id, "m1"), MessageDelivery::Failed) << "not left queued";
  Drain();
  EXPECT_TRUE(relay_->Sent().empty());
}

TEST_F(StoredResendTest, AGroupMessageGoesAgainToItsMembers) {
  const Thread group = MakeGroup(GroupSyncState::Active);
  Add(group.id, "g-m1", MessageDelivery::Failed);
  auto sent = mesh_->ResendStoredMessage(group.id, "g-m1");
  ASSERT_TRUE(sent) << sent.error().message;
  Drain();
  ASSERT_EQ(relay_->SentWithId("g-m1"), 1u) << "one record, to the one other member";
  EXPECT_EQ(relay_->Sent().front().recipient_account_id.value_or(""), bob_.account_id);
  EXPECT_EQ(Delivery(group.id, "g-m1"), MessageDelivery::Relayed);
}

TEST_F(StoredResendTest, AGroupWeWereRemovedFromOrStillCheckingSendsNothing) {
  for (const auto& [state, error] : {std::pair{GroupSyncState::Removed, group_roster_sync::kGroupRemovedError},
                                     std::pair{GroupSyncState::Checking, group_roster_sync::kGroupCheckingError}}) {
    const Thread group = MakeGroup(state);
    const std::string id = std::string("g-") + error;
    Add(group.id, id, MessageDelivery::Failed);
    auto sent = mesh_->ResendStoredMessage(group.id, id);
    ASSERT_FALSE(sent);
    EXPECT_EQ(sent.error().message, error);
    EXPECT_EQ(Delivery(group.id, id), MessageDelivery::Failed) << "left as it was";
  }
  Drain();
  EXPECT_TRUE(relay_->Sent().empty());
}

// The resume: what was still queued shows queued from the first frame, goes once at the first sync, and a tap
// racing the resume makes no second copy.
TEST_F(StoredResendTest, AfterAStartTheQueuedRowsShowQueuedThenGoOnceEvenWithATapRacing) {
  Add(chat_.id, "q1", MessageDelivery::Pending);
  Add(chat_.id, "q2", MessageDelivery::Pending, 120'000, ChatContentType::Attachment);
  Add(chat_.id, "old", MessageDelivery::Pending, kResumeQueuedMaxAgeMs + 60'000);
  Add(chat_.id, "failed-by-old-app", MessageDelivery::Failed);
  mesh_->PrimeQueuedResume();
  EXPECT_TRUE(mesh_->SendStartedMs("q1")) << "queued, not red, before the first sync";
  EXPECT_TRUE(mesh_->SendStartedMs("q2"));
  EXPECT_FALSE(mesh_->SendStartedMs("old"));
  EXPECT_EQ(Delivery(chat_.id, "old"), MessageDelivery::Failed) << "too old: red at once";
  EXPECT_FALSE(mesh_->SendStartedMs("failed-by-old-app"));
  EXPECT_EQ(Delivery(chat_.id, "failed-by-old-app"), MessageDelivery::Failed) << "left as it was";

  relay_->Hold();
  std::thread resume([this]() { mesh_->ResumeQueuedSends(); });
  std::thread tap([this]() { (void)mesh_->ResendStoredMessage(chat_.id, "q1"); });
  resume.join();
  tap.join();
  mesh_->ResumeQueuedSends(); // a second sync: nothing again
  relay_->Release();
  Drain();
  EXPECT_EQ(relay_->SentWithId("q1"), 1u) << "the tap and the resume: one copy";
  for (const RelayEnvelope& envelope : relay_->Sent()) {
    EXPECT_TRUE(envelope.relay_wake_hint.empty()) << "the start's resend wakes nobody either";
  }
  EXPECT_EQ(relay_->SentWithId("q2"), 1u);
  EXPECT_EQ(relay_->SentWithId("old"), 0u);
  EXPECT_EQ(relay_->SentWithId("failed-by-old-app"), 0u);
  EXPECT_EQ(Delivery(chat_.id, "q1"), MessageDelivery::Relayed);
  EXPECT_EQ(Delivery(chat_.id, "q2"), MessageDelivery::Relayed);
  EXPECT_FALSE(mesh_->SendStartedMs("q1"));
}

TEST_F(StoredResendTest, AfterAStartAGroupsEventStillQueuedGoesAgainOnceAndArrives) {
  // A membership event of ours, still queued when the app stopped: hidden in this 1:1 chat, so no red mark would ever
  // send it again. The start sends it, as itself, once.
  ThreadMessage fact = OurFact("leave", MessageDelivery::Pending, util::NowUnixMs() - 60'000);
  fact.sender_contact_id = identity_.Get()->account_id;
  fact.thread_id = chat_.id;
  ASSERT_TRUE(store_.AppendMessage(fact));
  mesh_->PrimeQueuedResume();
  EXPECT_TRUE(mesh_->SendStartedMs("leave"));
  mesh_->ResumeQueuedSends();
  Drain();
  EXPECT_EQ(relay_->SentWithId("leave"), 1u);
  EXPECT_EQ(Delivery(chat_.id, "leave"), MessageDelivery::Relayed);
  for (const RelayEnvelope& envelope : relay_->Sent()) {
    EXPECT_TRUE(envelope.relay_wake_hint.empty()) << "a Fact with no line wakes nobody";
  }
}

TEST_F(StoredResendTest, AResumedSendRefusedForGoodEndsRed) {
  Add(chat_.id, "q1", MessageDelivery::Pending);
  relay_->SetFail(true);
  mesh_->ResumeQueuedSends();
  Drain();
  EXPECT_EQ(Delivery(chat_.id, "q1"), MessageDelivery::Failed);
  EXPECT_FALSE(mesh_->SendStartedMs("q1")) << "nothing of it is tried any more: the red mark";
}

// Evidence for the transport owner (no code change): a device-pair copy that never arrives (here: lost on the way)
// leaves a hole in that pair's numbering on the recipient. Driven through the real relay poll path of the recipient's
// orchestrator: one copy, the hole, then five genuine messages, the sender answering every history ask empty. Recorded:
// the decision for each message, the history asks the recipient makes (MaybeRepairGap), and whether the empty answers
// close the pair's hole.
TEST_F(StoredResendTest, ADevicePairHoleIsAskedAboutOnEveryLaterMessageAndNeverCloses) {
  const LocalIdentity me = *identity_.Get();
  mesh_->SetProfileDataDir(dir_.string());
  mesh_->SetRelayClients(MeshDeliveryOrchestrator::RelayClients{
      .preferred = relay_, .history = relay_, .sender = relay_.get(), .inboxes = {RelayInbox{"https://r", relay_}}});
  // Carol, a peer whose card we keep, writes to this device in her pair with it.
  test::TestAccount carol = test::TestAccount::Make();
  ASSERT_TRUE(keys_.AddAccountCard(carol.DeviceCard(), util::NowUnixMs(), "test"));
  InMemoryConversationStore carol_store;
  ASSERT_TRUE(carol_store.SetDek(TestDek(9)));
  InMemoryPeerSessions carol_psk(carol_store);
  ASSERT_TRUE(carol_psk.SetDek(TestDek(9)));
  const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(me.account_id, me.peer_id);
  const ByteVector my_device_kem = Base64Decode(me.device_kem_public_key_b64).value();
  auto seal = [&](const std::string& text) {
    ThreadMessage message;
    message.id = util::GenerateUuid();
    message.text = text;
    message.timestamp = util::NowUnixMs();
    auto copy = SealPairCopy(message, carol.account_id, SendRelayOptions{}, carol_psk, pair, my_device_kem);
    EXPECT_TRUE(copy) << copy.error().message;
    RelayEnvelope envelope = BuildDirectEnvelope(
        message, SendRelayOptions{}, EnvelopeSender{carol.account_id, carol.device.peer_id, std::nullopt},
        ThreadChannel::E2ePublic, me.account_id, {DeviceCopy(me.peer_id, std::move(*copy))}, NextRelayOrderKey());
    test::SignEnvelopeAs(carol, envelope);
    return envelope;
  };
  auto poll = [&](RelayEnvelope envelope) {
    relay_->Deliver(std::move(envelope));
    const int acks_before = relay_->Acks();
    mesh_->SyncInboxFromWake(true);
    // The poll runs on a background worker and the batch is taken in from it, neither of which a drain waits for
    // (Background work is not counted): wait for the batch to be taken in and acked, then drain what the ingest
    // started. Without the wait a slow runner reached the check before the message (Windows CI, 2026-11-24).
    for (int i = 0; i < 10000 && relay_->Acks() == acks_before; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_GT(relay_->Acks(), acks_before) << "the mailbox was never taken in";
    Drain();
    Drain(); // the repair the ingest started, on its own worker turn
  };

  poll(seal("one"));  // seq 1
  (void)seal("lost"); // seq 2: never reaches us
  DirectChatTarget from_carol;
  from_carol.peer_identity_kind = "account";
  from_carol.peer_identity_value = carol.account_id;
  from_carol.channel = ThreadChannel::E2ePublic;
  auto thread = store_.FindDirectThread(from_carol);
  ASSERT_TRUE(thread && *thread) << "the first message made the chat";
  const size_t asks_before = relay_->HistoryAsks().size();
  std::vector<size_t> asks_after_each;
  for (int n = 1; n <= 5; ++n) {
    poll(seal("genuine " + std::to_string(n))); // seq 3..7
    asks_after_each.push_back(relay_->HistoryAsks().size() - asks_before);
  }
  auto rows = store_.GetMessagesPage((*thread)->id, std::nullopt, 100);
  ASSERT_TRUE(rows);
  EXPECT_EQ(rows->size(), 6u) << "every genuine message is read (nothing held back by the hole)";

  // What the pair's numbering holds after the empty answers.
  const uint32_t epoch = 1;
  auto pair_state = store_.GetPeerSyncState((*thread)->id, epoch, carol.device.peer_id);
  ASSERT_TRUE(pair_state);
  const std::vector<ChatHistoryRequest> asks = relay_->HistoryAsks();
  std::string ranges;
  for (const ChatHistoryRequest& ask : asks) {
    ranges += " [" + std::to_string(ask.min_sender_seq.value_or(0)) + "," +
              std::to_string(ask.max_sender_seq.value_or(0)) + "]";
  }
  RecordProperty("history_asks_after_each_message",
                 std::to_string(asks_after_each[0]) + "," + std::to_string(asks_after_each[1]) + "," +
                     std::to_string(asks_after_each[2]) + "," + std::to_string(asks_after_each[3]) + "," +
                     std::to_string(asks_after_each[4]));
  std::cout << "[ evidence ] history asks after each of 5 messages (cumulative): " << asks_after_each[0] << ","
            << asks_after_each[1] << "," << asks_after_each[2] << "," << asks_after_each[3] << "," << asks_after_each[4]
            << "; ranges:" << ranges << "; pair contiguous=" << pair_state->contiguous_peer_seq
            << " phase=" << static_cast<int>(pair_state->phase) << " loaded_max=" << pair_state->loaded_max_seq
            << std::endl;
  // Today's behaviour, as observed (the report files it): one ask per later message, and the pair's hole stays open.
  EXPECT_EQ(asks_after_each.back(), 5u) << "one history ask per message after the hole";
  EXPECT_EQ(pair_state->contiguous_peer_seq, 1u) << "the empty answers do not close the device pair's hole";
  EXPECT_EQ(pair_state->phase, PeerSyncPhase::Gap);
}

/** A private chat with Bob, whose messages come in through a relay as the hub takes them. */
class MissingMessagesTest : public StoredResendTest {
protected:
  void SetUp() override {
    StoredResendTest::SetUp();
    mesh_->SetProfileDataDir(dir_.string());
    mesh_->SetRelayClients(MeshDeliveryOrchestrator::RelayClients{
        .preferred = relay_, .history = relay_, .sender = relay_.get(), .inboxes = {RelayInbox{"https://r", relay_}}});
    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = bob_.account_id;
    target.channel = ThreadChannel::E2e;
    private_chat_ = store_.FindOrCreateDirectThread(target, "", "Bob").value();
    PeerSessionRecord session;
    session.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(private_chat_));
    session.session_epoch = 1;
    session.master_psk_b64 = Base64Encode(master_);
    session.psk_verified_at = 1;
    ASSERT_TRUE(psk_.Save(session));
  }

  RelayEnvelope FromBob(const uint64_t seq) const {
    const std::string account_id = identity_.Get()->account_id;
    RelayEnvelope envelope;
    envelope.envelope_version = kRelayEnvelopeVersion;
    envelope.message_id = "bob-" + std::to_string(seq);
    envelope.sender_contact_id = bob_.account_id;
    envelope.route.kind = "direct";
    envelope.route.channel = ThreadChannel::E2e;
    envelope.timestamp = static_cast<int64_t>(seq);
    E2eEncryptParams params;
    params.text = "text";
    params.channel = CryptoChannel::E2e;
    params.peer_contact_id = account_id;
    params.sender_contact_id = bob_.account_id;
    params.message_id = envelope.message_id;
    params.sender_seq = envelope.sender_seq = seq;
    params.session_epoch = envelope.session_epoch = 1;
    params.timestamp = envelope.timestamp;
    envelope.body.e2e.payload_b64 = E2eRelayPayloadCodec::EncryptText(params, master_).value();
    envelope.stream_key = BuildCanonicalRelayStreamKey(account_id, bob_.account_id, ThreadChannel::E2e, 1);
    test::SignEnvelopeAs(bob_, envelope);
    return envelope;
  }
  /** Bob's message `seq` is taken in; what it started may still run. */
  void Arrive(const uint64_t seq) {
    relay_->Deliver(FromBob(seq));
    const int acks_before = relay_->Acks();
    mesh_->SyncInboxFromWake(true);
    for (int i = 0; i < 10000 && relay_->Acks() == acks_before; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the poll runs where no drain waits for it
    }
    ASSERT_GT(relay_->Acks(), acks_before) << "the mailbox was never taken in";
  }
  void Settle() {
    Drain();
    Drain(); // the ask a message started, on its own worker turn
  }
  void Take(const uint64_t seq) {
    Arrive(seq);
    Settle();
  }
  PeerSyncState State() const { return store_.GetPeerSyncState(private_chat_.id, 1).value(); }
  /** The neighbours of each gap asked for, in the order of the asks. */
  std::vector<std::pair<uint64_t, uint64_t>> Asked() {
    std::vector<std::pair<uint64_t, uint64_t>> asked;
    for (const ChatHistoryRequest& ask : relay_->HistoryAsks()) {
      asked.emplace_back(ask.min_sender_seq.value_or(0), ask.max_sender_seq.value_or(0));
    }
    return asked;
  }

  const ByteVector master_ = ByteVector(kMasterPskSize, 0x5a);
  Thread private_chat_;
};
using Asks = std::vector<std::pair<uint64_t, uint64_t>>;

// A message that opens a gap asks for it, one that follows a message held does not ask again. The person goes on
// without them: the gap is over, and one that comes all the same is taken.
TEST_F(MissingMessagesTest, AGapIsAskedForOnceAndEndsAsThePersonSays) {
  const std::string& chat = private_chat_.id;
  Take(1);
  EXPECT_FALSE(mesh_->ContinueWithoutMissing(chat_.id)) << "a public chat has no such gap";
  ASSERT_TRUE(mesh_->ContinueWithoutMissing(chat)) << "nothing is missing: nothing changes";
  EXPECT_EQ(State().contiguous_peer_seq, 1u);
  EXPECT_EQ(Asked(), Asks{});
  Take(4);
  EXPECT_EQ(State().phase, PeerSyncPhase::Gap);
  EXPECT_EQ(Asked(), (Asks{{1, 4}}));
  Take(5);
  Take(6);
  EXPECT_EQ(Asked(), (Asks{{1, 4}})) << "each follows one held";
  EXPECT_EQ(State().phase, PeerSyncPhase::Gap);

  ASSERT_TRUE(mesh_->ContinueWithoutMissing(chat));
  EXPECT_EQ(State().phase, PeerSyncPhase::Ok);
  EXPECT_EQ(State().contiguous_peer_seq, 6u);
  Take(3);
  EXPECT_EQ(State().phase, PeerSyncPhase::Ok);
  EXPECT_TRUE(store_.GetMessage(chat, "bob-3")->has_value()) << "late, and taken";
  Take(7);
  EXPECT_EQ(State().contiguous_peer_seq, 7u);
  EXPECT_EQ(Asked().size(), 1u);
}

// Our chat started over, and what goes out first in the new epoch, a reaction over the cap, is not made: the other side
// follows on our first message, with nothing missing before it.
TEST_F(MissingMessagesTest, NothingIsMissingToTheOtherSideOfAChatStartedOver) {
  const std::string& chat = private_chat_.id;
  Side bob(0x40, bob_);
  auto own_card = mesh_->OwnAccountCards().Card(util::NowUnixMs());
  ASSERT_TRUE(own_card) << own_card.error().message;
  const std::string me = identity_.Get()->account_id;
  bob.cards[me] = *own_card;
  DirectChatTarget target = DirectChatTargetOf(private_chat_);
  target.peer_identity_value = me;
  const std::string bobs_chat = bob.store->FindOrCreateDirectThread(target, "", "Alice").value().id;
  PeerSessionRecord session;
  session.key = E2eRelayPayloadCodec::ChatTargetFromThread(target);
  session.session_epoch = 1;
  session.master_psk_b64 = Base64Encode(master_);
  session.psk_verified_at = 1;
  ASSERT_TRUE(bob.psk->Save(session));
  size_t read = 0;
  const auto bob_reads_all = [&] {
    Drain();
    const std::vector<RelayEnvelope> sent = relay_->Sent();
    for (; read < sent.size(); ++read) {
      const RelayReceiveOutcome outcome = bob.Receive(sent[read]);
      EXPECT_TRUE(outcome.persisted) << read;
      EXPECT_FALSE(outcome.opened_gap) << read;
    }
  };
  const auto react = [&](const std::string& target_id) {
    SendRelayOptions options;
    options.content_type = ChatContentType::Annotation;
    options.payload_json = BuildReactionPayloadJson(kAnnotationTypeReaction, target_id, "👍");
    return mesh_->SendUserMessage(chat, "👍", options);
  };
  const auto before = mesh_->SendUserMessage(chat, "before", {});
  ASSERT_TRUE(before) << before.error().message;
  for (size_t i = 0; i < kMaxAnnotationsPerTarget; ++i) {
    ASSERT_TRUE(react(before->id));
  }
  bob_reads_all();

  ASSERT_TRUE(mesh_->StartNewSecureChat(chat));
  EXPECT_FALSE(react(before->id)) << "over the cap";
  ASSERT_TRUE(mesh_->SendUserMessage(chat, "after", {}));
  ASSERT_TRUE(mesh_->SendUserMessage(chat, "and on", {}));
  bob_reads_all();

  EXPECT_EQ(bob.store->GetChatTargetSessionEpoch(bobs_chat).valueOr(0), 2u);
  const PeerSyncState state = bob.store->GetPeerSyncState(bobs_chat, 2).value();
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
  EXPECT_EQ(state.contiguous_peer_seq, 2u);
}

// The messages of one gap come in whatever order: the one that opened it asked for all of them.
TEST_F(MissingMessagesTest, TheMissingOnesOfAGapAskForNothingAsTheyCome) {
  const struct {
    const char* what;
    std::vector<uint64_t> order;
  } rows[] = {{"newest first", {10, 9, 8, 7, 6, 5, 4, 3, 2}},
              {"every other one, newest first", {20, 18, 16, 14, 12}},
              {"from the middle out", {30, 25, 26, 24, 27, 23}}};
  uint64_t held = 1;
  Take(held);
  Asks asked;
  for (const auto& row : rows) {
    SCOPED_TRACE(row.what);
    const uint64_t newest = row.order.front();
    for (const uint64_t seq : row.order) {
      Take(seq);
    }
    asked.emplace_back(held, newest);
    EXPECT_EQ(Asked(), asked);
    ASSERT_TRUE(mesh_->ContinueWithoutMissing(private_chat_.id));
    held = newest;
  }
}

// While one ask of a chat runs, the gaps that open are left for one more after it.
TEST_F(MissingMessagesTest, GapsThatOpenDuringAnAskAreAskedForTogetherAfterIt) {
  const struct {
    const char* what;
    std::vector<uint64_t> order;
    Asks asked;
  } rows[] = {
      // The ask that runs goes on through the later gaps it finds; then all that are left are asked for, once.
      {"upwards", {1, 3, 5, 7, 9}, {{1, 3}, {3, 5}, {5, 7}, {7, 9}, {1, 3}, {3, 5}, {5, 7}, {7, 9}}},
      {"downwards", {39, 37, 35, 33, 31}, {{37, 39}, {31, 33}, {33, 35}, {35, 37}, {37, 39}}},
  };
  for (const auto& row : rows) {
    SCOPED_TRACE(row.what);
    ASSERT_TRUE(store_.SetPeerSyncState(private_chat_.id, 1, DefaultPeerSyncState()));
    const size_t before = Asked().size();
    relay_->HoldHistory(true);
    Arrive(row.order[0]);
    Arrive(row.order[1]);
    ASSERT_TRUE(relay_->WaitForHistoryAsks(before + 1));
    for (size_t i = 2; i < row.order.size(); ++i) {
      Arrive(row.order[i]);
    }
    EXPECT_EQ(Asked().size(), before + 1) << "one at a time";
    relay_->HoldHistory(false);
    Settle();
    const Asks all = Asked();
    EXPECT_EQ(Asks(all.begin() + static_cast<std::ptrdiff_t>(before), all.end()), row.asked);
  }
}

// An ask nobody answers holds back no gap that opens once its time is over, and its late end stops no later ask.
TEST_F(MissingMessagesTest, AnAskThatIsNeverAnsweredHoldsALaterGapBackForItsTimeOnly) {
  relay_->HoldHistory(true);
  Arrive(1);
  Arrive(3);
  ASSERT_TRUE(relay_->WaitForHistoryAsks(1));
  Arrive(5);
  mesh_->SetMissingAskWithinForTest(0);
  Arrive(7);
  ASSERT_TRUE(relay_->WaitForHistoryAsks(2)) << "the first is still out";
  mesh_->SetMissingAskWithinForTest(int64_t{3'600'000});
  EXPECT_EQ(Asked(), (Asks{{1, 3}, {1, 3}})) << "what opened within its time waited";
  relay_->HoldHistory(false);
  Settle();
  EXPECT_EQ(Asked().size(), 6u) << "each went on through the three gaps";
  Take(9);
  const Asks all = Asked();
  EXPECT_EQ(Asks(all.begin() + 6, all.end()), (Asks{{1, 3}, {3, 5}, {5, 7}, {7, 9}}));
}

// --- A chat held while the recipient has not added us -----------------------------------------------------------

const Error kStrangerQuota = AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded");

size_t HeldLines(InMemoryConversationStore& store, const std::string& thread_id) {
  auto rows = store.GetMessagesPage(thread_id, std::nullopt, 1000);
  size_t count = 0;
  for (const ThreadMessage& row : rows ? *rows : std::vector<ThreadMessage>{}) {
    count += StrangerHeldRowProbe(row) ? 1 : 0;
  }
  return count;
}

TEST_F(StoredResendTest, AStrangerQuotaRefusalHoldsTheChatWithOneLineAndTheGrantFreesIt) {
  relay_->SetRefusal(kStrangerQuota);
  for (const char* id : {"m1", "m2", "m3", "m4"}) {
    Add(chat_.id, id, MessageDelivery::Failed); // a burst already on its way when the first refusal came
  }
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m1"));
  Drain();
  EXPECT_TRUE(mesh_->ChatSendHeld(chat_.id)) << "held: the recipient has not added us";
  EXPECT_EQ(HeldLines(store_, chat_.id), 1u);
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Pending) << "the probe stays queued (clock)";
  for (const char* id : {"m2", "m3", "m4"}) {
    ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, id));
  }
  Drain();
  EXPECT_EQ(HeldLines(store_, chat_.id), 1u) << "three more refusals: still one line";
  auto line = store_.GetMessage(chat_.id, StrangerHeldRowId("m1"));
  ASSERT_TRUE(line && *line);
  EXPECT_FALSE((*line)->relay_visible) << "local: never sent";
  EXPECT_TRUE(StrangerHeldLineShown(store_, **line));

  // A restart while held: the state is read back from the store, from the first frame.
  {
    MeshDeliveryOrchestrator restarted(store_, contacts_, identity_, relay_, inbox_, keys_, psk_, roster_);
    EXPECT_TRUE(restarted.ChatSendHeld(chat_.id));
  }

  // Their grant arrives: what was held back goes at once, the chat is free and the line gone.
  relay_->SetRefusal(std::nullopt);
  const size_t before = relay_->Sent().size();
  mesh_->OnGrantReceived(bob_.account_id);
  Drain();
  EXPECT_GE(relay_->Sent().size(), before + 4) << "the probe and the others, at once";
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Relayed);
  EXPECT_FALSE(mesh_->ChatSendHeld(chat_.id));
  EXPECT_FALSE(StrangerHeldLineShown(store_, **line));
}

TEST_F(StoredResendTest, WhenTheRetriesRunOutTheProbeFailsWithItsPlainReasonAndTheChatIsFree) {
  std::vector<DeliveryNotice> notices;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice& notice) { notices.push_back(notice); });
  relay_->SetRefusal(kStrangerQuota);
  Add(chat_.id, "m1", MessageDelivery::Failed);
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m1"));
  Drain();
  ASSERT_TRUE(mesh_->ChatSendHeld(chat_.id));
  // Each backoff over (a grant that is not one, as far as the relay is concerned: it still refuses).
  for (int round = 0; round < 20 && Delivery(chat_.id, "m1") == MessageDelivery::Pending; ++round) {
    mesh_->OnGrantReceived(bob_.account_id);
    Drain();
  }
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Failed);
  EXPECT_FALSE(mesh_->ChatSendHeld(chat_.id)) << "the next send may try again";
  ASSERT_EQ(notices.size(), 1u);
  EXPECT_EQ(notices[0].send, SendFailure::NotAddedYet) << "the red mark says why, plainly";
}

TEST_F(StoredResendTest, AnotherRefusalReasonDoesNotHoldTheChat) {
  relay_->SetRefusal(AppError::Auth(Err::Auth::RateLimited, "Relay rate limit exceeded"));
  Add(chat_.id, "m1", MessageDelivery::Failed);
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m1"));
  Drain();
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Pending) << "queued, as any retryable refusal";
  EXPECT_FALSE(mesh_->ChatSendHeld(chat_.id));
  EXPECT_EQ(HeldLines(store_, chat_.id), 0u);
}

// A Fact of ours is never held as a stranger's message and never charged (MESSAGE_CATEGORIES.md § Fact rules): a
// recipient that charges takes it without a payment, and a stranger quota's refusal leaves it queued, no line.
TEST_F(StoredResendTest, AFactIsNeverChargedAndNeverHoldsTheChat) {
  InitiationBillingStore billing(dir_.string());
  ASSERT_TRUE(billing.RelayAsksPayment(bob_.account_id, 100));
  mesh_->SetInitiationBillingStore(&billing);
  relay_->SetRefusal(kStrangerQuota);
  ThreadMessage fact = OurFact("fact", MessageDelivery::Failed, util::NowUnixMs() - 1000);
  fact.sender_contact_id = identity_.Get()->account_id;
  fact.thread_id = chat_.id;
  ASSERT_TRUE(store_.AppendMessage(fact));
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "fact")) << "not refused for want of a payment";
  Drain();
  EXPECT_EQ(Delivery(chat_.id, "fact"), MessageDelivery::Pending) << "queued, as any retryable refusal";
  EXPECT_FALSE(mesh_->ChatSendHeld(chat_.id));
  EXPECT_EQ(HeldLines(store_, chat_.id), 0u);
  relay_->SetRefusal(std::nullopt);
  mesh_->SetInitiationBillingStore(nullptr);
}

// After a restart the queued messages of a chat go again in the order they were written — whatever order the
// store lists them in — and, refused for the stranger quota, still in that order once the grant comes.
TEST_F(StoredResendTest, AfterARestartAChatsQueuedMessagesGoInTheOrderWritten) {
  const std::vector<std::string> written = {"w1", "w2", "w3", "w4", "w5"};
  // Stored out of order (the outbox lists by when each record was last written).
  for (const int i : {3, 0, 4, 1, 2}) {
    Add(chat_.id, written[static_cast<size_t>(i)], MessageDelivery::Pending, 60'000 - i * 1000);
  }
  relay_->SetRefusal(kStrangerQuota);
  mesh_->ResumeQueuedSends();
  Drain();
  relay_->SetRefusal(std::nullopt);
  const size_t refused = relay_->Sent().size();
  mesh_->OnGrantReceived(bob_.account_id);
  Drain();
  std::vector<std::string> accepted;
  const std::vector<RelayEnvelope> sent = relay_->Sent();
  for (size_t i = refused; i < sent.size(); ++i) {
    accepted.push_back(sent[i].message_id);
  }
  EXPECT_EQ(accepted, written) << "what the recipient stores, in its order of arrival";
  for (const std::string& id : written) {
    EXPECT_EQ(Delivery(chat_.id, id), MessageDelivery::Relayed);
  }
}

// Pre-PR review 1: a resend takes a first send's preparation. A pair restored without our numbering (Reset chats keeps
// public sessions, restart_pending) starts its next epoch before the copy is sealed, and the peer reads the copy.
TEST_F(StoredResendTest, AResendInARestoredPairStartsItsNextEpochFirstAndThePeerReadsIt) {
  Side bob(0x40, bob_);
  auto own_card = mesh_->OwnAccountCards().Card(util::NowUnixMs());
  ASSERT_TRUE(own_card) << own_card.error().message;
  bob.cards[identity_.Get()->account_id] = *own_card;

  Add(chat_.id, "m0", MessageDelivery::Failed);
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m0"));
  Drain();
  ASSERT_EQ(relay_->Sent().size(), 1u);
  ASSERT_TRUE(bob.Receive(relay_->Sent().back()).persisted) << "the pair's session as it was";

  const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(bob_.account_id, bob_.device.peer_id);
  auto before = psk_.Load(pair);
  ASSERT_TRUE(before && before->has_value());
  const uint32_t old_epoch = (*before)->session_epoch;
  PeerSessionRecord restored = **before;
  restored.restart_pending = true; // as SessionsAChatResetKeeps leaves it
  ASSERT_TRUE(psk_.Save(restored));

  Add(chat_.id, "m1", MessageDelivery::Failed);
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m1"));
  Drain();
  auto after = psk_.Load(pair);
  ASSERT_TRUE(after && after->has_value());
  EXPECT_EQ((*after)->session_epoch, old_epoch + 1) << "the next epoch, not a rewound count in the old one";
  EXPECT_FALSE((*after)->restart_pending);
  ASSERT_EQ(relay_->Sent().size(), 2u);
  const RelayEnvelope copy = relay_->Sent().back();
  ASSERT_EQ(copy.message_id, "m1");
  const RelayReceiveOutcome read = bob.Receive(copy);
  EXPECT_TRUE(read.persisted) << "the peer follows the new epoch and keeps the message";
  ASSERT_TRUE(read.persisted_message);
  EXPECT_EQ(read.persisted_message->id, "m1");
}

// A recipient that charges, and no way to pay: a new send is refused before anything is stored or sent; a resend of a
// row of that chat is refused the same way — never sent blindly — and the start's resume of one ends red rather than
// queued.
TEST_F(StoredResendTest, ARecipientThatChargesRefusesAResendAsItRefusesANewSend) {
  InitiationBillingStore billing(dir_.string());
  ASSERT_TRUE(billing.RelayAsksPayment(bob_.account_id, 100)); // no card known here: the relay's word
  mesh_->SetInitiationBillingStore(&billing);

  auto fresh = mesh_->SendUserMessage(chat_.id, "new", SendRelayOptions{});
  ASSERT_FALSE(fresh) << "the gate a new send meets";
  const std::string refusal = fresh.error().message;

  Add(chat_.id, "tapped", MessageDelivery::Failed);
  auto tapped = mesh_->ResendStoredMessage(chat_.id, "tapped");
  ASSERT_FALSE(tapped);
  EXPECT_EQ(tapped.error().message, refusal) << "the same refusal";
  EXPECT_EQ(Delivery(chat_.id, "tapped"), MessageDelivery::Failed);

  Add(chat_.id, "queued", MessageDelivery::Pending);
  mesh_->ResumeQueuedSends();
  Drain();
  EXPECT_EQ(Delivery(chat_.id, "queued"), MessageDelivery::Failed) << "red, not left queued";
  EXPECT_FALSE(mesh_->SendStartedMs("queued"));
  EXPECT_TRUE(relay_->Sent().empty()) << "nothing went to the relay";
  mesh_->SetInitiationBillingStore(nullptr);
}

// What a first message costs and what is booked for it, for every row the book may hold and every price a card, a relay or
// the peer may have named: a price is refused with nothing booked, stored or sent; none opens the pair; an open pair owes
// nothing.
TEST_F(StoredResendTest, AFirstMessageIsRefusedForAPriceAndOpensAFreePair) {
  int priced = 0;
  int free = 0;
  int open = 0;
  for (const auto& row : pricing::testing::FirstContactRows()) {
    SCOPED_TRACE(row.Text());
    InitiationBillingStore billing((dir_ / "row").string());
    std::filesystem::remove_all(dir_ / "row");
    billing.SetCardFloors([&row](const std::string&) -> std::optional<InitiationCardFloor> {
      return row.card_floor ? std::optional<InitiationCardFloor>({.floor_minor = *row.card_floor}) : std::nullopt;
    });
    if (row.kept) {
      ASSERT_TRUE(billing.Set(bob_.account_id, *row.kept));
    }
    const InitiationPeerBilling before = billing.Get(bob_.account_id);
    const size_t stored = store_.GetMessages(chat_.id)->size();
    mesh_->SetInitiationBillingStore(&billing);
    const auto sent = mesh_->SendUserMessage(chat_.id, "hello", SendRelayOptions{});
    mesh_->SetInitiationBillingStore(nullptr);
    const InitiationPeerBilling after = billing.Get(bob_.account_id);
    EXPECT_EQ(after.offer_minor, before.offer_minor);
    EXPECT_EQ(after.floor_minor, before.floor_minor);
    EXPECT_EQ(after.relay_floor_minor, before.relay_floor_minor);
    if (!row.open && row.asked > 0) {
      ++priced;
      ASSERT_FALSE(sent);
      EXPECT_EQ(sent.error().message, "payment_unavailable: cannot pay " + std::to_string(row.asked) + " " +
                                          kPricingCurrencyDisplayName + " yet");
      EXPECT_EQ(after.state, before.state) << "nothing booked";
      EXPECT_EQ(store_.GetMessages(chat_.id)->size(), stored) << "nothing stored";
      continue;
    }
    ++(row.open ? open : free);
    ASSERT_TRUE(sent) << sent.error().message;
    EXPECT_EQ(after.state, InitiationBillingState::Open);
    EXPECT_EQ(store_.GetMessages(chat_.id)->size(), stored + 1);
  }
  Drain();
  EXPECT_EQ(relay_->Sent().size(), static_cast<size_t>(free + open)) << "nothing of the refused ones went";
  EXPECT_GT(priced, 100);
  EXPECT_GT(free, 100);
  EXPECT_GT(open, 100);
}

// A relay refuses for a price. What Bob charges is on the card he signed: it asks for nothing, so the message ends red, and
// the next ones still go. When his card has a price, they are held before anything is stored.
TEST_F(StoredResendTest, ARelaysPriceHoldsNoSendThatTheCardLetsGo) {
  InitiationBillingStore billing(dir_.string());
  billing.SetCardFloors([this](const std::string& peer) -> std::optional<InitiationCardFloor> {
    const auto kept = keys_.Kept(peer);
    const auto floor = kept && *kept ? KeptInitiationFloor(**kept) : std::nullopt;
    return floor ? std::optional<InitiationCardFloor>({.floor_minor = *floor, .issued_at = (*kept)->issued_at})
                 : std::nullopt;
  });
  mesh_->SetInitiationBillingStore(&billing);
  const Error price = AppError::Network(Err::Network::PaymentRequired, "initiation_floor=100");
  relay_->SetRefusal(price);
  const auto refused = mesh_->SendUserMessage(chat_.id, "one", SendRelayOptions{});
  ASSERT_TRUE(refused);
  Drain();
  Drain(); // the card is fetched again on a worker
  EXPECT_EQ(Delivery(chat_.id, refused->id), MessageDelivery::Failed);
  EXPECT_TRUE(billing.IsOpen(bob_.account_id));
  relay_->SetRefusal(std::nullopt);
  const auto next = mesh_->SendUserMessage(chat_.id, "two", SendRelayOptions{});
  ASSERT_TRUE(next) << next.error().message;
  Drain();
  EXPECT_EQ(Delivery(chat_.id, next->id), MessageDelivery::Relayed);

  AccountCard card = bob_.DeviceCard();
  card.initiation_floor = 7;
  card.issued_at = util::NowUnixMs();
  card = SignAccountCard(card, [this](const ByteVector& bytes) { return bob_.Sign(bytes); }).value();
  ASSERT_TRUE(keys_.AddAccountCard(card, util::NowUnixMs(), "test"));
  relay_->SetRefusal(price);
  ASSERT_TRUE(mesh_->SendUserMessage(chat_.id, "three", SendRelayOptions{}));
  Drain();
  Drain();
  EXPECT_FALSE(billing.IsOpen(bob_.account_id));
  EXPECT_EQ(billing.Get(bob_.account_id).floor_minor, 7) << "his price, not the relay's 100";
  EXPECT_FALSE(mesh_->SendUserMessage(chat_.id, "four", SendRelayOptions{}));

  // His grant, signed too, lets us in for nothing: a relay that asks all the same closes no pair.
  InMemoryRelayGrantStore grants;
  mesh_->SetRelayGrantStore(&grants);
  ASSERT_TRUE(grants.PutReceived(
      IssueRelayGrant(bob_.account_id, identity_.Get()->account_id, util::NowUnixMs(), [this](const ByteVector& bytes) {
        return bob_.Sign(bytes);
      }).value()));
  ASSERT_TRUE(billing.MarkOpen(bob_.account_id));
  ASSERT_TRUE(mesh_->SendUserMessage(chat_.id, "five", SendRelayOptions{}));
  Drain();
  Drain();
  EXPECT_TRUE(billing.IsOpen(bob_.account_id));
  relay_->SetRefusal(std::nullopt);
  mesh_->SetRelayGrantStore(nullptr);
  mesh_->SetInitiationBillingStore(nullptr);
}

// Pre-PR review 2: a new message typed after a start, before the first sync, waits behind the chat's rows the start
// sends again: the relay gets them in the order written.
TEST_F(StoredResendTest, ANewMessageBeforeTheFirstSyncGoesAfterTheChatsQueuedRows) {
  Add(chat_.id, "q1", MessageDelivery::Pending, 120'000);
  Add(chat_.id, "q2", MessageDelivery::Pending, 60'000);
  mesh_->PrimeQueuedResume();
  relay_->Hold();
  auto typed = mesh_->SendUserMessage(chat_.id, "third", SendRelayOptions{});
  ASSERT_TRUE(typed) << typed.error().message;
  mesh_->ResumeQueuedSends(); // the first sync
  relay_->Release();
  Drain();
  std::vector<std::string> order;
  for (const RelayEnvelope& envelope : relay_->Sent()) {
    order.push_back(envelope.message_id);
  }
  EXPECT_EQ(order, (std::vector<std::string>{"q1", "q2", typed->id}));
  for (const std::string& id : {std::string("q1"), std::string("q2"), typed->id}) {
    EXPECT_EQ(Delivery(chat_.id, id), MessageDelivery::Relayed) << id;
  }
}

// --- Our other devices get a message only once it is through ------------------------------------------------------

class MirrorTest : public StoredResendTest {
protected:
  void SetUp() override {
    StoredResendTest::SetUp();
    mesh_->SetOnMirrorForTest([this](const ThreadMessage& sent, const SentCopyTarget& target) {
      std::lock_guard lock(mirror_mu_);
      mirrored_.push_back({sent, target});
    });
  }
  size_t MirroredCount(const std::string& id) {
    std::lock_guard lock(mirror_mu_);
    return static_cast<size_t>(
        std::count_if(mirrored_.begin(), mirrored_.end(), [&](const auto& entry) { return entry.first.id == id; }));
  }
  std::mutex mirror_mu_;
  std::vector<std::pair<ThreadMessage, SentCopyTarget>> mirrored_;
};

TEST_F(MirrorTest, AMessageAcceptedAtOnceIsMirroredOnceAfterTheRelayTookIt) {
  relay_->Hold();
  auto sent = mesh_->SendUserMessage(chat_.id, "hello", SendRelayOptions{});
  ASSERT_TRUE(sent) << sent.error().message;
  ASSERT_TRUE(relay_->WaitForSends(1));
  EXPECT_EQ(MirroredCount(sent->id), 0u) << "not while the relay has not answered";
  relay_->Release();
  Drain();
  EXPECT_EQ(MirroredCount(sent->id), 1u);
  std::lock_guard lock(mirror_mu_);
  EXPECT_EQ(mirrored_.front().second.peer_account, bob_.account_id);
  EXPECT_EQ(mirrored_.front().first.text, "hello");
}

// A Fact we sent in a 1:1 chat (an invitation's line, a group's event) reaches our other devices as any message of the
// chat does: once it is through. Signaling never does.
TEST_F(MirrorTest, AFactOnTheStreamIsMirroredAsAnyMessageOfTheChat) {
  SendRelayOptions fact;
  fact.content_type = ChatContentType::System;
  fact.payload_json = R"({"control_type":"group_invite","detail":"{}"})";
  fact.sender_contact_id = identity_.Get()->account_id; // as a membership event's row names its sender
  auto sent = mesh_->SendUserMessage(chat_.id, "Group invitation", fact);
  ASSERT_TRUE(sent) << sent.error().message;
  SendRelayOptions hidden = fact;
  hidden.payload_json = R"({"control_type":"member_left","detail":"{}"})";
  auto left = mesh_->SendUserMessage(chat_.id, "Left", hidden);
  ASSERT_TRUE(left) << left.error().message;
  SendRelayOptions signal = fact;
  signal.payload_json = R"({"control_type":"call_invite","detail":"{}"})";
  auto ring = mesh_->SendUserMessage(chat_.id, "", signal);
  ASSERT_TRUE(ring) << ring.error().message;
  Drain();
  EXPECT_EQ(MirroredCount(sent->id), 1u) << "a line";
  EXPECT_EQ(MirroredCount(left->id), 1u) << "a Fact with no line: the sibling files it hidden, as this device does";
  EXPECT_EQ(MirroredCount(ring->id), 0u) << "a Signal is no message of the chat";
}

TEST_F(MirrorTest, RefusedThenAcceptedIsMirroredOnceAfterTheAcceptance) {
  relay_->SetRefusal(kStrangerQuota);
  auto sent = mesh_->SendUserMessage(chat_.id, "hello", SendRelayOptions{});
  ASSERT_TRUE(sent);
  Drain();
  EXPECT_EQ(MirroredCount(sent->id), 0u) << "queued (held): our other devices show nothing yet";
  relay_->SetRefusal(std::nullopt);
  mesh_->OnGrantReceived(bob_.account_id);
  Drain();
  EXPECT_EQ(MirroredCount(sent->id), 1u);
  mesh_->ResumeQueuedSends();
  Drain();
  EXPECT_EQ(MirroredCount(sent->id), 1u) << "once";
}

TEST_F(MirrorTest, AMessageThatFailsForGoodIsNeverMirrored) {
  relay_->SetFail(true);
  auto sent = mesh_->SendUserMessage(chat_.id, "hello", SendRelayOptions{});
  ASSERT_TRUE(sent);
  Drain();
  EXPECT_EQ(Delivery(chat_.id, sent->id), MessageDelivery::Failed);
  EXPECT_EQ(MirroredCount(sent->id), 0u) << "a sibling never shows as sent what did not go out";
}

TEST_F(MirrorTest, AResumedMessageIsMirroredOnceItIsThroughAndAPictureCarriesItsPayload) {
  Add(chat_.id, "q1", MessageDelivery::Pending, 60'000, ChatContentType::Attachment);
  ThreadMessage row = *(*store_.GetMessage(chat_.id, "q1"));
  row.payload_json = R"({"url":"https://r/api/relay/v1/blob/b1/download?t=x","mime":"image/jpeg"})";
  ASSERT_TRUE(store_.UpdateMessage(row));
  mesh_->ResumeQueuedSends();
  Drain();
  mesh_->ResumeQueuedSends();
  Drain();
  ASSERT_EQ(MirroredCount("q1"), 1u);
  std::lock_guard lock(mirror_mu_);
  EXPECT_EQ(mirrored_.front().first.payload_json, row.payload_json) << "what the sibling needs to download it";
}

TEST_F(MirrorTest, AGroupMessageIsMirroredOnceAMemberGotIt) {
  const Thread group = MakeGroup(GroupSyncState::Active);
  relay_->Hold();
  auto sent = mesh_->SendGroupMessage(group.id, "hi all", SendRelayOptions{});
  ASSERT_TRUE(sent) << sent.error().message;
  ASSERT_TRUE(relay_->WaitForSends(1));
  EXPECT_EQ(MirroredCount(sent->id), 0u);
  relay_->Release();
  Drain();
  ASSERT_EQ(MirroredCount(sent->id), 1u);
  std::lock_guard lock(mirror_mu_);
  EXPECT_EQ(mirrored_.front().second.group_id, "g1");
}

// --- A recipient on none of the https relays, whose node relay takes the message -----------------------------------

class NodeRelayRowTest : public MirrorTest {
protected:
  void SetUp() override {
    MirrorTest::SetUp();
    relay_->SetRefusal(AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
    sender_ = std::make_unique<RelaySendCoordinator>();
    sender_->SetOurRelays({{"https://ours.example/api/relay", relay_}});
    sender_->SetAmpClients([this](const AmpRelay&) -> std::shared_ptr<IRelayClient> { return node_; });
    sender_->SetBackground([this](std::function<void()> copy) {
      std::lock_guard lock(copies_mu_);
      copies_.push_back(std::move(copy));
    });
    RelayRoutes routes = mesh_->RecipientRelayRoutes();
    routes.amp_relays_of = [this](const std::string& account) {
      return account == bob_.account_id
                 ? std::vector<AmpRelay>{{.relay_id = RelayId::FromRaw(ByteVector(kRelayIdBytes, 0x51)).value()}}
                 : std::vector<AmpRelay>{};
    };
    routes.grant_held = [this](const std::string& account) { return account == bob_.account_id; };
    sender_->SetRoutes(std::move(routes));
    sender_->SetOnCopyAccepted(mesh_->CopyAcceptedHook());
    mesh_->SetRelayClients({.preferred = relay_, .history = relay_, .sender = sender_.get(), .inboxes = {}});
    mesh_->SetOnDeliveryNotice([this](const DeliveryNotice& notice) { notices_.push_back(notice.kind); });
    groups_ = std::make_unique<GroupMembershipWorkflow>(store_, contacts_, identity_, roster_, gate_,
                                                        messaging_.emplace(*mesh_), keys_);
    mesh_->SetGroupMembership(groups_.get());
  }
  void TearDown() override {
    (void)AppRuntime::DrainWorkersThenUI();
    mesh_->SetGroupMembership(nullptr);
    groups_.reset();
    StoredResendTest::TearDown();
  }
  /** What went to the node relay's lane runs now, and what follows from its answer. */
  void RunNodeCopies() {
    std::vector<std::function<void()>> now;
    {
      std::lock_guard lock(copies_mu_);
      now.swap(copies_);
    }
    for (auto& copy : now) {
      copy();
    }
    Drain();
  }

  std::shared_ptr<RecordingRelay> node_ = std::make_shared<RecordingRelay>();
  std::unique_ptr<RelaySendCoordinator> sender_;
  std::mutex copies_mu_;
  std::vector<std::function<void()>> copies_;
  std::vector<DeliveryNotice::Kind> notices_; // on the UI thread, read after a drain
  GroupInviteGate gate_{[](const std::string&) { return GroupInviteGate::InviterStanding::Contact; }, roster_};
  std::optional<HubGroupMembershipMessaging> messaging_;
  std::unique_ptr<GroupMembershipWorkflow> groups_;
};

TEST_F(NodeRelayRowTest, ItsRowIsDeliveredOurDevicesGetItOnceAndATapSendsNothing) {
  auto sent = mesh_->SendUserMessage(chat_.id, "hello", SendRelayOptions{});
  ASSERT_TRUE(sent) << sent.error().message;
  Drain();
  EXPECT_EQ(Delivery(chat_.id, sent->id), MessageDelivery::Pending) << "their node relay has not answered";
  EXPECT_EQ(MirroredCount(sent->id), 0u);
  RunNodeCopies();
  EXPECT_EQ(Delivery(chat_.id, sent->id), MessageDelivery::Relayed);
  EXPECT_EQ((*store_.GetMessage(chat_.id, sent->id))->relays.size(), 1u) << "the relay that took it";
  EXPECT_EQ(MirroredCount(sent->id), 1u);
  EXPECT_TRUE(notices_.empty()) << "nothing failed";

  EXPECT_FALSE(mesh_->ResendStoredMessage(chat_.id, sent->id)) << "delivered: never sent again";
  Drain();
  RunNodeCopies();
  EXPECT_EQ(node_->SentWithId(sent->id), 1u);
  EXPECT_EQ(relay_->SentWithId(sent->id), 1u);
  EXPECT_EQ(MirroredCount(sent->id), 1u);
}

TEST_F(NodeRelayRowTest, AMessageSentAgainEndsWithItToo) {
  Add(chat_.id, "m1", MessageDelivery::Failed);
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat_.id, "m1"));
  Drain();
  RunNodeCopies();
  EXPECT_EQ(Delivery(chat_.id, "m1"), MessageDelivery::Relayed);
  EXPECT_EQ(MirroredCount("m1"), 1u);
}

TEST_F(NodeRelayRowTest, RefusedThereTooItsRowFailsWithOneNotice) {
  node_->SetFail(true);
  auto sent = mesh_->SendUserMessage(chat_.id, "hello", SendRelayOptions{});
  ASSERT_TRUE(sent);
  Drain();
  RunNodeCopies();
  EXPECT_EQ(Delivery(chat_.id, sent->id), MessageDelivery::Failed);
  EXPECT_EQ(MirroredCount(sent->id), 0u);
  EXPECT_EQ(notices_, std::vector<DeliveryNotice::Kind>{DeliveryNotice::Kind::SendFailed});
}

TEST_F(NodeRelayRowTest, AGroupMemberItReachesIsNotMissed) {
  const Thread group = MakeGroup(GroupSyncState::Active);
  auto sent = mesh_->SendGroupMessage(group.id, "hi all", SendRelayOptions{});
  ASSERT_TRUE(sent) << sent.error().message;
  Drain();
  RunNodeCopies();
  EXPECT_EQ(Delivery(group.id, sent->id), MessageDelivery::Relayed);
  EXPECT_FALSE(groups_->IsMemberUnreachable("g1", bob_.account_id));
  EXPECT_TRUE(notices_.empty());
  EXPECT_EQ(MirroredCount(sent->id), 1u);

  node_->SetFail(true);
  auto missed = mesh_->SendGroupMessage(group.id, "and this", SendRelayOptions{});
  ASSERT_TRUE(missed);
  Drain();
  RunNodeCopies();
  EXPECT_TRUE(groups_->IsMemberUnreachable("g1", bob_.account_id)) << "the check above is not empty";
  EXPECT_FALSE(notices_.empty());
}

// --- The control lane obeys the signed-out rule as chat sends do -------------------------------------------------

/**
 * (No direct link is wired into this fixture — amp_links is null — so a control send can only reach the relay fake;
 * the "nothing sent" checks below are not vacuous because a listed device's send shows up after the same Drain.)
 * Alice's device as the account's newest list leaves it out: a restored device of her account issued a fresh list. */
class SignedOutControlTest : public StoredResendTest {
protected:
  /** This device hears the account's fresh list, issued by another device of the account that lists only itself. */
  void SignOut() {
    ASSERT_TRUE(mesh_->OwnAccountCards().Card(util::NowUnixMs())) << "this device keeps its own list first";
    const LocalIdentity mine = *identity_.Get();
    const std::filesystem::path other_dir = dir_ / "restored";
    std::filesystem::create_directories(other_dir);
    IdentityStore other_identity(other_dir.string(), "restored");
    ASSERT_TRUE(other_identity.SetDek(TestDek(3)));
    ASSERT_TRUE(other_identity.LoadOrCreate());
    LocalIdentity restored = *other_identity.Get();
    restored.account_id = mine.account_id;
    restored.account_signing_public_key_b64 = mine.account_signing_public_key_b64;
    restored.account_signing_private_key_b64 = mine.account_signing_private_key_b64;
    restored.kem_public_key_b64 = mine.kem_public_key_b64;
    restored.kem_private_key_b64 = mine.kem_private_key_b64;
    restored.card_intent = kCardIntentFresh;
    ASSERT_TRUE(other_identity.Update(restored));
    PeerSigningKeyStore signing;
    PeerKemKeyStore kem;
    InMemoryPeerCardStore rows;
    PeerCards cards(rows);
    AccountKeyResolver keys(signing, kem, cards, directory_);
    OwnCards other(other_identity, keys);
    auto fresh = other.Card(util::NowUnixMs() + 10);
    ASSERT_TRUE(fresh) << fresh.error().message;
    ASSERT_TRUE(mesh_->OwnAccountCards().Learn(*fresh, util::NowUnixMs() + 20));
    ASSERT_TRUE(mesh_->OwnAccountCards().SignedOut());
  }

  /** A call invite as the call stack builds it: an identified system message. */
  static ThreadMessage Invite() {
    ThreadMessage control;
    control.id = util::GenerateUuid();
    control.text = "call_invite";
    control.content_type = ChatContentType::System;
    control.timestamp = util::NowUnixMs();
    return control;
  }

  static void ExpectSignedOut(const Error& error) {
    EXPECT_EQ(error.message, SignedOutSendError().message);
    EXPECT_EQ(error.code, SignedOutSendError().code);
  }
};

TEST_F(SignedOutControlTest, ASignedOutDevicesCallInviteIsRefusedLikeItsTextAndNothingGoesOut) {
  SignOut();
  auto text = mesh_->SendUserMessage(chat_.id, "hello");
  ASSERT_FALSE(text);
  auto sent = mesh_->SendControl(bob_.account_id, Invite(), /*urgent=*/true);
  ASSERT_FALSE(sent);
  ExpectSignedOut(sent.error());
  EXPECT_EQ(sent.error().message, text.error().message);
  Drain();
  EXPECT_TRUE(relay_->Sent().empty());
}

TEST_F(SignedOutControlTest, ASignedOutDeviceSendsNoControlToManyAndEachResultSaysWhy) {
  SignOut();
  std::vector<ControlSend> sends;
  sends.push_back(ControlSend{.peer_identity = bob_.account_id, .control = Invite()});
  sends.push_back(ControlSend{.peer_identity = "account:carol", .control = Invite()});
  std::vector<ControlSendResult> got;
  bool done = false;
  mesh_->SendControlToMany(std::move(sends), [&](std::vector<ControlSendResult> results) {
    got = std::move(results);
    done = true;
  });
  Drain();
  ASSERT_TRUE(done) << "the caller is always told";
  ASSERT_EQ(got.size(), 2u);
  EXPECT_EQ(got[0].peer_identity, bob_.account_id);
  EXPECT_EQ(got[1].peer_identity, "account:carol");
  for (const ControlSendResult& result : got) {
    ASSERT_FALSE(result.queued);
    ExpectSignedOut(result.queued.error());
  }
  EXPECT_TRUE(relay_->Sent().empty());
}

TEST_F(SignedOutControlTest, ADeviceOnTheListStillSendsItsControl) {
  ASSERT_FALSE(mesh_->OwnAccountCards().SignedOut());
  auto sent = mesh_->SendControl(bob_.account_id, Invite(), /*urgent=*/true);
  ASSERT_TRUE(sent) << sent.error().message;
  Drain(); // with no wait on the relay fake: Drain alone carries the outbox worker through, so "nothing sent" is real
  EXPECT_EQ(relay_->Sent().size(), 1u);
  std::vector<ControlSendResult> got;
  mesh_->SendControlToMany({ControlSend{.peer_identity = bob_.account_id, .control = Invite()}},
                           [&](std::vector<ControlSendResult> results) { got = std::move(results); });
  Drain();
  ASSERT_EQ(got.size(), 1u);
  EXPECT_TRUE(got[0].queued);
  EXPECT_EQ(relay_->Sent().size(), 2u);
}

} // namespace
} // namespace pp::messaging
