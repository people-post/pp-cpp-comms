// A message to a person with several devices, of which only some got it: what the others are still owed.
#include "messaging/hub/InboxController.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "messaging/hub/tests/OurOtherDevice.h"
#include "core/people/RelayGrantSigner.h"
#include "delivery/testing/InMemoryDeliveryStores.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "messaging/GroupE2ePayloadCodec.h"

#include "common/Utilities.h"
#include "common/runtime/AppRuntime.h"
#include "conversation/OwedCopyMemory.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "core/error/AppError.h"
#include "core/net/AccountKeyResolver.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/ContactsStore.h"
#include "core/people/DirectoryShadowCache.h"
#include "core/people/IdentityStore.h"
#include "core/people/PeerCards.h"
#include "core/people/PeerKemKeyStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/testing/InMemoryPeerCards.h"
#include "delivery/testing/FakePeerReach.h"
#include "messaging/testing/TestAccount.h"
#include "pricing/InitiationBillingStore.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

ByteVector Dek(const uint8_t seed) {
  return ByteVector(kDataEncryptionKeySize, seed);
}

/** Which message went for which devices. */
class Copies {
public:
  void Took(const RelayEnvelope& envelope) {
    std::lock_guard lock(mu_);
    for (const RelayCopy& copy : RelayCopiesOf(envelope)) {
      taken_.emplace_back(envelope.message_id, copy.recipient_device);
    }
  }
  size_t Of(const std::string& message_id, const std::string& device) {
    std::lock_guard lock(mu_);
    return static_cast<size_t>(std::count(taken_.begin(), taken_.end(), std::pair(message_id, device)));
  }

private:
  std::mutex mu_;
  std::vector<std::pair<std::string, std::string>> taken_;
};

/** A relay the recipient is registered on, or not. */
class RegisteringRelay final : public IRelayClient {
public:
  Roe<void> Send(const RelayEnvelope& envelope) override {
    if (on_send) {
      on_send(envelope);
    }
    if (const auto refusal = refusals.find(envelope.message_id); refusal != refusals.end()) {
      return refusal->second;
    }
    if (!knows_them) {
      return AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered");
    }
    copies.Took(envelope);
    return {};
  }
  /** Our mailbox: each record is read once. */
  void Put(RelayEnvelope record) {
    std::lock_guard lock(mu_);
    ours_.push_back(std::move(record));
  }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override {
    std::lock_guard lock(mu_);
    RelayPollResult result;
    result.messages.swap(ours_);
    result.next_cursor = result.messages.empty() ? "" : "c" + std::to_string(++read_);
    return result;
  }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return RelayDeleteResult{}; }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return ChatHistoryResponse{}; }

  std::atomic<bool> knows_them{false};
  /** Set between sends: called with each, and what it says to a message. */
  std::function<void(const RelayEnvelope&)> on_send;
  std::map<std::string, Error> refusals;
  Copies copies;

private:
  std::mutex mu_;
  std::vector<RelayEnvelope> ours_;
  int read_ = 0;
};

/** Links to the devices the reach says are linked, and to no other; notes whom it was asked to open. */
class LinksOnly final : public IDirectMessageClient {
public:
  explicit LinksOnly(delivery::FakePeerReach& reach) : reach_(reach) {}
  bool IsPeerReachable(const std::string& key) const override { return reachable || reach_.Linked(key); }
  bool IsPeerConnected(const std::string& key) const override { return reach_.Linked(key); }
  void SendEnvelopeAsync(const std::string& key, const RelayEnvelope& envelope,
                         std::function<void(DirectSendRoe)> on_done) override {
    if (before_answer) {
      before_answer();
    }
    const bool linked = reach_.Linked(key) && !broken;
    if (broken) {
      ++lost;
      if (on_lost) {
        on_lost(envelope);
      }
    } else if (linked) {
      copies.Took(envelope);
    } else {
      ++dials;
      dialled.Took(envelope);
    }
    if (on_done) {
      on_done(linked ? DirectSendRoe() : DirectSendRoe(DirectSendFailure::Of(DirectSendErr::NotConfirmed, "no link")));
    }
  }
  std::atomic<int> dials{0};
  Copies dialled;
  /** A link to each device could be had. */
  std::atomic<bool> reachable{false};
  /** A link that is up and takes nothing, and what was lost on it. */
  std::atomic<bool> broken{false};
  std::atomic<int> lost{0};
  /** Set between sends: runs ahead of every answer. */
  std::function<void()> before_answer;
  /** Set between sends: called with each that is lost, before it is told. */
  std::function<void(const RelayEnvelope&)> on_lost;
  Copies copies;

private:
  delivery::FakePeerReach& reach_;
};

class LinkedNetwork final : public RecordsNetwork {
public:
  LinkedNetwork(delivery::FakePeerReach& reach, std::shared_ptr<LinksOnly> links)
      : reach_(reach), links_(std::move(links)) {}
  void SetPorts(Ports ports) override { none_->SetPorts(std::move(ports)); }
  void SetProfileDataDir(std::string dir) override { none_->SetProfileDataDir(std::move(dir)); }
  void SetContent(std::shared_ptr<CasStore> content) override { none_->SetContent(std::move(content)); }
  bool Attach(WorkerPost post) override { return none_->Attach(std::move(post)); }
  void Detach() override { none_->Detach(); }
  bool Attached() const override { return none_->Attached(); }
  std::shared_ptr<IDirectMessageClient> DirectChat() const override { return links_; }
  std::shared_ptr<IAccountCardExchange> AccountCards() const override { return none_->AccountCards(); }
  std::shared_ptr<IChatHistoryPeerClient> History() const override { return none_->History(); }
  std::shared_ptr<IChatBlobPeerClient> BlobClient() const override { return none_->BlobClient(); }
  std::shared_ptr<IChatBlobPeerService> BlobService() const override { return none_->BlobService(); }
  std::shared_ptr<delivery::IRelayLinks> RelayLinks() override { return none_->RelayLinks(); }
  IPeerReach& Reach() override { return reach_; }
  const IPeerReach& Reach() const override { return reach_; }
  delivery::Audience CardAudience() const override { return none_->CardAudience(); }
  void RegisterEndpoint(const std::string&, const std::string&) override {}
  void RegisterEndpoints(const std::string&, const std::vector<std::string>&) override {}
  void SecondPassed() override {}
  void ReachDevice(const std::string& peer_id, std::function<void(bool)> done) override {
    none_->ReachDevice(peer_id, std::move(done));
  }

private:
  delivery::FakePeerReach& reach_;
  std::shared_ptr<LinksOnly> links_;
  std::unique_ptr<RecordsNetwork> none_ = NoRecordsNetwork();
};

/** Bo has a phone and a laptop; we have a link to the phone. */
class OwedCopiesTest : public ::testing::Test {
protected:
  OwedCopiesTest()
      : dir_(std::filesystem::temp_directory_path() / ("pp_owed_copies_" + util::GenerateUuid())),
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
    ASSERT_TRUE(identity_.SetDek(Dek(3)) && psk_.SetDek(Dek(3)) && store_.SetDek(Dek(3)));
    ASSERT_TRUE(identity_.LoadOrCreate());
    AccountCard card{.keys = bo_.Card(), .nickname = "Bo", .issued_at = 1000};
    card.devices = test::Devices({"phone", "laptop"});
    const AccountCard signed_card =
        SignAccountCard(card, [this](const ByteVector& bytes) { return bo_.Sign(bytes); }).value();
    ASSERT_TRUE(keys_.AddAccountCard(signed_card, util::NowUnixMs(), "test"));
    reach_.SetReaches(bo_.account_id, true);
    reach_.SetLinked(phone_, true);
    mesh_ = std::make_unique<MeshDeliveryOrchestrator>(
        store_, contacts_, identity_, relay_, inbox_, keys_, psk_, roster_, nullptr,
        [this](RecordsNetwork::Stores) { return std::make_unique<LinkedNetwork>(reach_, links_); });
    mesh_->KeepOwedCopies(&rows_);
    mesh_->SetRelayGrantStore(&grants_);
    GrantUs();
    chat_ = store_
                .FindOrCreateDirectThread({.peer_identity_kind = "account",
                                           .peer_identity_value = bo_.account_id,
                                           .channel = ThreadChannel::E2ePublic},
                                          "", "Bo")
                .value()
                .id;
  }
  void TearDown() override {
    (void)AppRuntime::DrainWorkersThenUI();
    mesh_.reset();
    AppRuntime::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  std::string GroupWithBo() {
    const std::string me = identity_.Get()->account_id;
    EXPECT_TRUE(roster_.UpsertMetadata({.group_id = "group:g", .owner_identity = me, .title = "g", .roster_epoch = 1}));
    EXPECT_TRUE(roster_.UpsertMember("group:g", {.member_identity = me, .role = MemberRole::Owner}));
    EXPECT_TRUE(roster_.UpsertMember("group:g", {.member_identity = bo_.account_id}));
    return store_.FindOrCreateGroupThread("group:g", "g", {})->id;
  }
  std::string OwnDevice() { return mesh_->OwnAccountCards().DevicePeerId().value(); }
  void Settle() {
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  }
  /** Bo lets us write to his mailbox, as a contact of his. */
  void GrantUs() {
    ASSERT_TRUE(grants_.PutReceived(IssueRelayGrant(bo_.account_id, identity_.Get()->account_id, util::NowUnixMs(),
                                                    [this](const ByteVector& bytes) { return bo_.Sign(bytes); })
                                        .value()));
  }
  static Error NoAnswer() { return AppError::Network(Err::Network::Timeout, "no answer"); }
  bool HasRows() { return !rows_.ListAccounts()->empty(); }
  MessageDelivery DeliveryOf(const std::string& chat, const std::string& id) {
    return store_.GetMessage(chat, id).value().value().delivery;
  }

  const test::TestAccount bo_ = test::TestAccount::Make();
  const std::string phone_ = test::PeerIdOf("phone");
  const std::string laptop_ = test::PeerIdOf("laptop");
  delivery::FakePeerReach reach_;
  std::shared_ptr<LinksOnly> links_ = std::make_shared<LinksOnly>(reach_);
  std::shared_ptr<RegisteringRelay> relay_ = std::make_shared<RegisteringRelay>();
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
  OwedCopyMemory rows_;
  InMemoryRelayGrantStore grants_;
  std::unique_ptr<MeshDeliveryOrchestrator> mesh_;
  std::string chat_;
};

TEST_F(OwedCopiesTest, ADeviceNobodyReachedGetsTheMessageWithTheNextOneTheRelayTakes) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first) << first.error().message;
  Settle();
  ASSERT_EQ(links_->copies.Of(first->id, phone_), 1u);
  ASSERT_EQ(links_->copies.Of(first->id, laptop_) + relay_->copies.Of(first->id, laptop_), 0u);
  EXPECT_EQ(DeliveryOf(chat_, first->id), MessageDelivery::Relayed) << "one of Bo's devices has it";

  relay_->knows_them = true;
  std::mutex mu;
  std::map<std::string, std::string> wakes; // by message
  relay_->on_send = [&](const RelayEnvelope& envelope) {
    std::lock_guard lock(mu);
    wakes[envelope.message_id] = envelope.relay_wake_hint;
  };
  const auto second = mesh_->SendUserMessage(chat_, "second");
  ASSERT_TRUE(second) << second.error().message;
  Settle();
  relay_->on_send = nullptr;
  ASSERT_EQ(relay_->copies.Of(second->id, laptop_), 1u);
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 1u) << "what it was owed goes too, once";
  EXPECT_FALSE(wakes[second->id].empty());
  EXPECT_TRUE(wakes[first->id].empty()) << "it wakes nobody";
  EXPECT_EQ(links_->copies.Of(first->id, phone_) + relay_->copies.Of(first->id, phone_), 1u) << "the phone has it";
  EXPECT_EQ(links_->dials, 0);
}

TEST_F(OwedCopiesTest, AGroupMembersDeviceNobodyReachedGetsItToo) {
  const std::string group = GroupWithBo();
  const auto first = mesh_->SendGroupMessage(group, "first");
  ASSERT_TRUE(first) << first.error().message;
  Settle();
  ASSERT_EQ(links_->copies.Of(first->id, phone_), 1u);
  ASSERT_EQ(links_->copies.Of(first->id, laptop_) + relay_->copies.Of(first->id, laptop_), 0u);

  relay_->knows_them = true;
  const auto second = mesh_->SendGroupMessage(group, "second");
  ASSERT_TRUE(second) << second.error().message;
  Settle();
  ASSERT_EQ(relay_->copies.Of(second->id, laptop_), 1u);
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 1u);
  EXPECT_EQ(links_->copies.Of(first->id, phone_) + relay_->copies.Of(first->id, phone_), 1u);
  EXPECT_EQ(links_->dials, 0);
}

TEST_F(OwedCopiesTest, ALinkToThatDeviceTakesItAtTheNextSync) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->copies.Of(first->id, laptop_), 0u) << "no link to it";
  reach_.SetLinked(laptop_, true);
  int by_relay = 0;
  relay_->on_send = [&by_relay](const RelayEnvelope&) { ++by_relay; };
  for (int sync = 0; sync < 2; ++sync) {
    mesh_->SyncInboxFromWake(false);
    Settle();
    EXPECT_EQ(links_->copies.Of(first->id, laptop_), 1u);
  }
  EXPECT_EQ(links_->copies.Of(first->id, phone_), 1u);
  EXPECT_EQ(by_relay, 0) << "a link that is up needs no relay";
  EXPECT_EQ(links_->dials, 0);
  EXPECT_FALSE(HasRows());
  EXPECT_EQ(DeliveryOf(chat_, first->id), MessageDelivery::Relayed);
}

// The relay's record is for both: one of them had a link by the time the relay said it does not know Bo.
TEST_F(OwedCopiesTest, ADeviceTheRecordDidNotReachOverALinkIsOwedIt) {
  reach_.SetLinked(phone_, false);
  relay_->on_send = [this](const RelayEnvelope&) { reach_.SetLinked(phone_, true); };
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  relay_->on_send = nullptr;
  ASSERT_EQ(links_->copies.Of(first->id, phone_), 1u);
  EXPECT_EQ(DeliveryOf(chat_, first->id), MessageDelivery::Relayed);
  const auto rows = rows_.ListFor(bo_.account_id);
  ASSERT_TRUE(rows && rows->size() == 1);
  EXPECT_EQ(rows->front().device, laptop_);
  EXPECT_EQ(rows->front().message_id, first->id);
}

// The laptop's copy ends, to nobody, while the phone's is still on its way: what the laptop is owed is kept then.
TEST_F(OwedCopiesTest, ADeviceIsOwedItAlsoWhenItsCopyEndsFirst) {
  std::atomic<bool> kept_first{false};
  links_->before_answer = [this, &kept_first] {
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!HasRows() && std::chrono::steady_clock::now() < by) {
      std::this_thread::yield();
    }
    kept_first = HasRows();
  };
  std::atomic<int> told{0};
  mesh_->SetOnDeliveryNotice([&told](const DeliveryNotice&) { ++told; });
  const auto sent = mesh_->SendUserMessage(chat_, "hello");
  ASSERT_TRUE(sent) << sent.error().message;
  Settle();
  links_->before_answer = nullptr;
  EXPECT_TRUE(kept_first);
  EXPECT_EQ(DeliveryOf(chat_, sent->id), MessageDelivery::Relayed);
  EXPECT_EQ(told, 0);
  ASSERT_TRUE(HasRows());

  reach_.SetLinked(laptop_, true);
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->copies.Of(sent->id, laptop_), 1u);
  EXPECT_FALSE(HasRows());
}

TEST_F(OwedCopiesTest, NothingIsKeptOfAMessageThatFailed) {
  reach_.SetLinked(phone_, false);
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  EXPECT_EQ(DeliveryOf(chat_, first->id), MessageDelivery::Failed) << "the sender's to send again";
  EXPECT_FALSE(HasRows());
}

// Each device's copy ends on its own, to nobody: the message fails once, and is the sender's to send again.
TEST_F(OwedCopiesTest, AMessageWhoseEveryCopyFailedIsToldOnceAndOwedToNobody) {
  links_->broken = true;
  std::atomic<int> told{0};
  mesh_->SetOnDeliveryNotice([&told](const DeliveryNotice&) { ++told; });
  const auto sent = mesh_->SendUserMessage(chat_, "hello");
  ASSERT_TRUE(sent) << sent.error().message;
  Settle();
  EXPECT_EQ(DeliveryOf(chat_, sent->id), MessageDelivery::Failed);
  EXPECT_EQ(told, 1);

  links_->broken = false;
  reach_.SetLinked(laptop_, true);
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->copies.Of(sent->id, laptop_), 0u);
  EXPECT_FALSE(HasRows());
}

// The row in the chat is not told how an owed copy ends, and the copy is tried once for each occasion.
TEST_F(OwedCopiesTest, AnOwedCopyThatDoesNotGoSaysNothingAndWaits) {
  int notices = 0;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice&) { ++notices; });
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  relay_->knows_them = true;
  relay_->refusals.emplace(first->id, NoAnswer());
  std::atomic<int> tries{0};
  relay_->on_send = [&](const RelayEnvelope& envelope) { tries += envelope.message_id == first->id ? 1 : 0; };
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "second"));
  Settle();
  EXPECT_EQ(tries, 1);
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(tries, 1) << "not queued: no relay took anything since";
  EXPECT_EQ(DeliveryOf(chat_, first->id), MessageDelivery::Relayed);
  EXPECT_EQ(notices, 0);
  EXPECT_TRUE(HasRows());

  relay_->refusals.clear();
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "third"));
  Settle();
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 1u);
  EXPECT_FALSE(HasRows());
  EXPECT_EQ(notices, 0);
}

// More than go at once, in one chat: each has its attempt, and an unanswered one is not left in the outbox's queue.
TEST_F(OwedCopiesTest, ManyOfOneChatGoEachOnce) {
  std::vector<std::string> ids;
  for (int n = 0; n < 12; ++n) {
    const auto sent = mesh_->SendUserMessage(chat_, "message " + std::to_string(n));
    ASSERT_TRUE(sent);
    ids.push_back(sent->id);
    Settle();
  }
  const auto to_laptop = [&] {
    return std::accumulate(ids.begin(), ids.end(), size_t{0},
                           [&](const size_t sum, const auto& id) { return sum + relay_->copies.Of(id, laptop_); });
  };
  const std::string unanswered = rows_.ListFor(bo_.account_id)->front().message_id;
  relay_->knows_them = true;
  relay_->refusals.emplace(unanswered, NoAnswer());
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "one more"));
  Settle();
  EXPECT_EQ(to_laptop(), 9u) << "ten at a time, and one had no answer";
  EXPECT_EQ(rows_.ListFor(bo_.account_id)->size(), 3u);
  relay_->refusals.clear();
  mesh_->RetryFailedOutbound();
  Settle();
  EXPECT_EQ(to_laptop(), 9u) << "nothing of it was queued";
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "and another"));
  Settle();
  for (const std::string& id : ids) {
    EXPECT_EQ(relay_->copies.Of(id, laptop_), 1u);
    EXPECT_EQ(links_->copies.Of(id, phone_), 1u);
  }
  EXPECT_FALSE(HasRows());
}

TEST_F(OwedCopiesTest, ManyGoOverALinkInOneSync) {
  std::vector<std::string> ids;
  for (int n = 0; n < 12; ++n) {
    const auto sent = mesh_->SendUserMessage(chat_, "message " + std::to_string(n));
    ASSERT_TRUE(sent);
    ids.push_back(sent->id);
    Settle();
  }
  reach_.SetLinked(laptop_, true);
  mesh_->SyncInboxFromWake(false);
  Settle();
  for (const std::string& id : ids) {
    EXPECT_EQ(links_->copies.Of(id, laptop_), 1u);
  }
  EXPECT_FALSE(HasRows());
}

// At a sync it is the link or nothing: no relay has said it knows Bo.
TEST_F(OwedCopiesTest, ALinkThatTakesNothingAtASyncIsNoWayToTheRelay) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  std::atomic<int> by_relay{0};
  relay_->on_send = [&by_relay](const RelayEnvelope&) { ++by_relay; };
  reach_.SetLinked(laptop_, true);
  links_->broken = true;
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->lost, 1);
  EXPECT_EQ(by_relay, 0);
  EXPECT_TRUE(HasRows());
  EXPECT_EQ(DeliveryOf(chat_, first->id), MessageDelivery::Relayed);
}

// What the relay answers to an owed copy: it takes these bytes at no time, or it does not know Bo after all.
TEST_F(OwedCopiesTest, ARefusalForGoodEndsItAndAnUnknownRecipientDoesNot) {
  const auto refused = mesh_->SendUserMessage(chat_, "refused");
  ASSERT_TRUE(refused);
  Settle();
  const auto unknown = mesh_->SendUserMessage(chat_, "unknown");
  ASSERT_TRUE(unknown);
  Settle();
  relay_->knows_them = true;
  relay_->refusals.emplace(refused->id, AppError::Network(Err::Network::HttpRejected, "400"));
  relay_->refusals.emplace(unknown->id,
                           AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
  links_->reachable = true;
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "next"));
  Settle();
  const auto rows = rows_.ListFor(bo_.account_id);
  ASSERT_TRUE(rows && rows->size() == 1);
  EXPECT_EQ(rows->front().message_id, unknown->id);
  EXPECT_EQ(links_->dialled.Of(refused->id, laptop_) + links_->dialled.Of(unknown->id, laptop_), 0u)
      << "it opens no link";
  EXPECT_EQ(DeliveryOf(chat_, refused->id), MessageDelivery::Relayed);
  EXPECT_EQ(DeliveryOf(chat_, unknown->id), MessageDelivery::Relayed);
}

TEST_F(OwedCopiesTest, ADeviceThatAskedForItIsOwedItNoMore) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  ASSERT_TRUE(HasRows());
  reach_.SetLinked(laptop_, true);
  mesh_->AnswerCopyAsk({.message_id = first->id, .to_device = OwnDevice(), .from_device = laptop_}, bo_.account_id);
  Settle();
  EXPECT_EQ(links_->copies.Of(first->id, laptop_), 1u);
  EXPECT_FALSE(HasRows());
}

// A copy that went by itself is no answer to an ask: the device that asks later is answered as ever.
TEST_F(OwedCopiesTest, AnOwedCopyTakesNothingOfWhatAnAskMayHave) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  reach_.SetLinked(laptop_, true);
  mesh_->SyncInboxFromWake(false);
  Settle();
  ASSERT_EQ(links_->copies.Of(first->id, laptop_), 1u);
  mesh_->AnswerCopyAsk({.message_id = first->id, .to_device = OwnDevice(), .from_device = laptop_}, bo_.account_id);
  Settle();
  EXPECT_EQ(links_->copies.Of(first->id, laptop_), 2u);
}

TEST_F(OwedCopiesTest, NothingGoesFromADeviceTheChatIsLockedOutOf) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  PeerSessionRecord record;
  record.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(store_.GetThread(chat_).value().value()));
  if (const auto kept = psk_.Load(record.key); kept && *kept) {
    record = **kept;
  }
  record.key_scope = PublicKeyScope::LockedOut;
  ASSERT_TRUE(psk_.Save(record));
  ASSERT_FALSE(mesh_->SendUserMessage(chat_, "second")) << "as a message now";
  reach_.SetLinked(laptop_, true);
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->copies.Of(first->id, laptop_), 0u);
  EXPECT_TRUE(HasRows());
}

// A pair restored without our numbering starts its next epoch before the copy is sealed, as for a first send.
TEST_F(OwedCopiesTest, AnOwedCopyInARestoredPairStartsItsNextEpoch) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(bo_.account_id, laptop_);
  const auto before = psk_.Load(pair);
  ASSERT_TRUE(before && *before);
  PeerSessionRecord restored = **before;
  restored.restart_pending = true;
  ASSERT_TRUE(psk_.Save(restored));
  reach_.SetLinked(laptop_, true);
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->copies.Of(first->id, laptop_), 1u);
  const auto after = psk_.Load(pair);
  ASSERT_TRUE(after && *after);
  EXPECT_EQ((*after)->session_epoch, restored.session_epoch + 1);
  EXPECT_FALSE((*after)->restart_pending);
}

// A relay takes few messages of a stranger, and those are for what the person writes: nothing goes by itself as one.
TEST_F(OwedCopiesTest, NothingGoesByItselfAsAStranger) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  ASSERT_TRUE(grants_.DropReceived(bo_.account_id));
  relay_->knows_them = true;
  std::atomic<int> without_grant_only{0};
  relay_->on_send = [&](const RelayEnvelope& envelope) {
    without_grant_only += envelope.relay_with_grant_only ? 0 : 1;
  };
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "second"));
  Settle();
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 0u);
  EXPECT_TRUE(HasRows());
  EXPECT_EQ(without_grant_only, 1) << "what the person wrote goes as ever";
  GrantUs();
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "third"));
  Settle();
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 1u);
  EXPECT_EQ(without_grant_only, 2) << "the owed copy is marked as one that goes with the grant only";
}

// A send of an owed copy that is called off ends too: the account's next ones go.
TEST_F(OwedCopiesTest, ACopyCalledOffOnItsWayHoldsNothingUp) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  relay_->knows_them = true;
  relay_->refusals.emplace(first->id,
                           AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
  relay_->on_send = [&](const RelayEnvelope& envelope) {
    if (envelope.message_id == first->id) {
      mesh_->CancelPendingSend(first->id);
    }
  };
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "second"));
  Settle();
  relay_->on_send = nullptr;
  relay_->refusals.clear();
  EXPECT_TRUE(HasRows());
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "third"));
  Settle();
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 1u);
  EXPECT_FALSE(HasRows());
}

// Deleted on another device of ours while its owed copy is on its way: that copy goes no other way, and the next go.
TEST_F(OwedCopiesTest, AnOwedCopyOfAMessageDeletedOnOurOtherDeviceEnds) {
  mesh_->SetRelayClients(MeshDeliveryOrchestrator::RelayClients{
      .preferred = relay_, .history = relay_, .sender = relay_.get(), .inboxes = {RelayInbox{"https://r", relay_}}});
  const test::TestDevice other = test::NamedDevice("ours");
  AccountCard card = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
  card.devices.push_back(other.Entry());
  card.issued_at += 1;
  ASSERT_TRUE(mesh_->OwnAccountCards().Learn(
      SignAccountCard(card, [this](const auto& bytes) { return identity_.SignAccountBytes(bytes); }).value(),
      util::NowUnixMs()));
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  ASSERT_TRUE(HasRows());
  const auto deleted = [&] {
    return store_.GetMessage(chat_, first->id).value()->content_type == ChatContentType::Deleted;
  };
  relay_->knows_them = true;
  reach_.SetLinked(laptop_, true);
  links_->broken = true;
  links_->on_lost = [&](const RelayEnvelope& envelope) {
    if (envelope.message_id != first->id || deleted()) {
      return;
    }
    // The relay is the way it would go next.
    relay_->Put(test::DeletedOnOurOtherDevice(identity_, other, first->id, {.peer_account = bo_.account_id}));
    mesh_->SyncInboxFromWake(true);
    for (int n = 0; n < 10'000 && !deleted(); ++n) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "second"));
  Settle();
  ASSERT_TRUE(deleted());
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 0u);
  const auto third = mesh_->SendUserMessage(chat_, "third");
  ASSERT_TRUE(third);
  Settle();
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 0u);
  EXPECT_EQ(relay_->copies.Of(third->id, laptop_), 1u) << "what is owed holds up nothing";
  EXPECT_FALSE(HasRows());
}

TEST_F(OwedCopiesTest, WhoLeftTheGroupGetsNothingOfItMore) {
  const std::string group = GroupWithBo();
  const auto first = mesh_->SendGroupMessage(group, "first");
  ASSERT_TRUE(first);
  Settle();
  ASSERT_TRUE(HasRows());
  ASSERT_TRUE(roster_.RemoveMember("group:g", bo_.account_id));
  relay_->knows_them = true;
  ASSERT_TRUE(mesh_->SendUserMessage(chat_, "to Bo alone"));
  Settle();
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 0u);
  EXPECT_FALSE(HasRows());
}

// The one rule: what is owed goes where a message sent now goes, with no look of its own at who the person is.
TEST_F(OwedCopiesTest, ABlockedContactIsOwedWhatASendWouldBring) {
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first);
  Settle();
  Contact bo;
  bo.id = "bo";
  bo.local.display_name = "Bo";
  bo.local.trust = TrustLevel::Blocked;
  bo.remote.ids.push_back({.kind = core::ContactIdKind::Account, .value = bo_.account_id, .primary = true});
  SyncContactMirrors(bo);
  ASSERT_TRUE(contacts_.Upsert(bo));
  ASSERT_TRUE(contacts_.IsAccountBlocked(bo_.account_id).value());
  relay_->knows_them = true;
  const auto second = mesh_->SendUserMessage(chat_, "second");
  ASSERT_TRUE(second);
  Settle();
  EXPECT_EQ(relay_->copies.Of(second->id, laptop_), 1u);
  EXPECT_EQ(relay_->copies.Of(first->id, laptop_), 1u);
}

// A message now would offer Bo a payment: that is for one the sender writes, never for one that goes by itself.
TEST_F(OwedCopiesTest, NothingGoesByItselfToAPersonWhoCharges) {
  InitiationBillingStore billing(dir_.string());
  mesh_->SetInitiationBillingStore(&billing);
  const auto first = mesh_->SendUserMessage(chat_, "first");
  ASSERT_TRUE(first) << first.error().message;
  Settle();
  ASSERT_TRUE(HasRows());
  reach_.SetLinked(laptop_, true);
  ASSERT_TRUE(billing.RelayAsksPayment(bo_.account_id, 100));
  mesh_->SyncInboxFromWake(false);
  Settle();
  EXPECT_EQ(links_->copies.Of(first->id, laptop_), 0u);
  EXPECT_TRUE(HasRows());
  mesh_->SetInitiationBillingStore(nullptr);
}

} // namespace
} // namespace pp::messaging
