// Which relays carried a message (ThreadMessage::relays): each relay the app read a record from, and each relay that
// accepted a copy it sent, is kept on the row once. Alice's app (stores, inbox, the real MeshDeliveryOrchestrator)
// reads two mailboxes, an https relay's and one on her own node's relay, that hand over the same record of Carol's.
#include "messaging/hub/InboxController.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "messaging/hub/PeerDisplaySources.h"

#include "common/Utilities.h"
#include "common/runtime/AppRuntime.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "core/net/certificate/RelayOrigins.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/AccountKeyResolver.h"
#include "core/people/ContactsStore.h"
#include "core/people/DirectoryShadowCache.h"
#include "core/people/IdentityStore.h"
#include "core/people/PeerCards.h"
#include "core/people/PeerKemKeyStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/testing/InMemoryPeerCards.h"
#include "delivery/OurNodeRelays.h"
#include "delivery/OutboundMessage.h"
#include "delivery/testing/InMemoryDeliveryStores.h"
#include "delivery/types/RelayStreamKey.h"
#include "messaging/GroupE2ePayloadCodec.h"
#include "messaging/testing/TestAccount.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr const char kHttpsRelay[] = "https://r.example/api/relay";

ByteVector TestDek(const uint8_t seed) {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(seed + i);
  }
  return dek;
}

std::string OurNodeRelayKey() {
  return NodeRelayKey(RelayId::FromRaw(ByteVector(kRelayIdBytes, 0x61)).value());
}

/** A relay mailbox: each poll hands over what was put in since. */
class MailboxRelay final : public IRelayClient {
public:
  void Put(RelayEnvelope envelope) {
    std::lock_guard lock(mu_);
    inbox_.push_back(std::move(envelope));
  }
  Roe<void> Send(const RelayEnvelope&) override { return {}; }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override {
    std::lock_guard lock(mu_);
    RelayPollResult result;
    result.messages.swap(inbox_);
    ++polls_;
    if (!result.messages.empty()) {
      result.next_cursor = "c" + std::to_string(polls_);
    }
    return result;
  }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override {
    std::lock_guard lock(mu_);
    ++acks_;
    return RelayDeleteResult{};
  }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  /** Batches the app took in and acked: the coordinator acks only after the receive pipeline has taken a batch. */
  int Acks() {
    std::lock_guard lock(mu_);
    return acks_;
  }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    ChatHistoryResponse response;
    response.session_epoch = request.session_epoch;
    return response;
  }

private:
  std::mutex mu_;
  std::vector<RelayEnvelope> inbox_;
  int polls_ = 0;
  int acks_ = 0;
};

class MessageRelaysTest : public ::testing::Test {
protected:
  MessageRelaysTest()
      : dir_(std::filesystem::temp_directory_path() / ("pp_message_relays_" + util::GenerateUuid())),
        identity_(dir_.string(), "test"),
        psk_(store_),
        roster_(store_),
        contacts_(dir_.string()),
        shadows_(directory_),
        labels_(contacts_, PeerDisplaySourcesFrom(shadows_)),
        inbox_(store_, contacts_, labels_, &shadows_),
        cards_(card_rows_),
        keys_(signing_, kem_, cards_, directory_),
        carol_psk_(carol_store_) {}

  void SetUp() override {
    EnsureSodiumInit();
    std::filesystem::create_directories(dir_);
    AppRuntime::Initialize(AppRuntimeConfig{});
    ASSERT_TRUE(identity_.SetDek(TestDek(3)) && psk_.SetDek(TestDek(3)) && store_.SetDek(TestDek(3)));
    ASSERT_TRUE(identity_.LoadOrCreate());
    me_ = *identity_.Get();
    carol_ = test::TestAccount::Make();
    ASSERT_TRUE(keys_.AddAccountCard(carol_.DeviceCard(), util::NowUnixMs(), "test"));
    ASSERT_TRUE(carol_store_.SetDek(TestDek(9)) && carol_psk_.SetDek(TestDek(9)));
    https_ = std::make_shared<MailboxRelay>();
    node_ = std::make_shared<MailboxRelay>();
    mesh_ =
        std::make_unique<MeshDeliveryOrchestrator>(store_, contacts_, identity_, https_, inbox_, keys_, psk_, roster_);
    mesh_->SetProfileDataDir(dir_.string());
    mesh_->SetRelayClients(MeshDeliveryOrchestrator::RelayClients{
        .preferred = https_,
        .history = https_,
        .sender = https_.get(),
        .inboxes = {RelayInbox{kHttpsRelay, https_}, RelayInbox{OurNodeRelayKey(), node_}}});
    mesh_->SetOnMessagesChanged([this] { ++changed_; });
  }

  void TearDown() override {
    (void)AppRuntime::DrainWorkersThenUI();
    mesh_.reset();
    AppRuntime::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  /** Carol's message to this device, sealed in her pair with it (the next number there) and signed. */
  RelayEnvelope FromCarol(const std::string& text) {
    const SendRelayOptions options;
    ThreadMessage message = NewOutboundMessage("carol-chat", text, options, util::GenerateUuid(), util::NowUnixMs());
    const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(me_.account_id, me_.peer_id);
    auto copy = SealPairCopy(message, carol_.account_id, options, carol_psk_, pair,
                             Base64Decode(me_.device_kem_public_key_b64).value());
    EXPECT_TRUE(copy) << copy.error().message;
    RelayEnvelope envelope = BuildDirectEnvelope(
        message, options, EnvelopeSender{carol_.account_id, carol_.device.peer_id, std::nullopt},
        ThreadChannel::E2ePublic, me_.account_id, {DeviceCopy(me_.peer_id, std::move(*copy))}, NextRelayOrderKey());
    test::SignEnvelopeAs(carol_, envelope);
    return envelope;
  }

  /** One forced sync (every mailbox polled) that hands over `records` from each relay in `relays`. */
  void Poll(const std::vector<std::shared_ptr<MailboxRelay>>& relays, const std::vector<RelayEnvelope>& records) {
    std::vector<int> acks_before;
    for (const auto& relay : relays) {
      for (const RelayEnvelope& record : records) {
        relay->Put(record);
      }
      acks_before.push_back(relay->Acks());
    }
    mesh_->SyncInboxFromWake(true);
    for (size_t r = 0; r < relays.size(); ++r) {
      for (int i = 0; i < 10000 && relays[r]->Acks() == acks_before[r]; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      ASSERT_GT(relays[r]->Acks(), acks_before[r]) << "mailbox " << r << " was never taken in";
    }
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  }

  std::optional<Thread> ChatWithCarol() {
    auto thread = store_.FindDirectThread(DirectChatTarget{.peer_identity_kind = "account",
                                                           .peer_identity_value = carol_.account_id,
                                                           .channel = ThreadChannel::E2ePublic});
    return thread && *thread ? std::optional<Thread>(**thread) : std::nullopt;
  }

  std::vector<std::string> RelaysOf(const std::string& thread_id, const std::string& message_id) {
    auto row = store_.GetMessage(thread_id, message_id);
    return row && *row ? (*row)->relays : std::vector<std::string>{};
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
  InMemoryConversationStore carol_store_;
  InMemoryPeerSessions carol_psk_;
  LocalIdentity me_;
  test::TestAccount carol_;
  std::shared_ptr<MailboxRelay> https_;
  std::shared_ptr<MailboxRelay> node_;
  std::unique_ptr<MeshDeliveryOrchestrator> mesh_;
  int changed_ = 0;
};

TEST_F(MessageRelaysTest, AMessageReadFromOneRelayNamesThatRelay) {
  const RelayEnvelope m1 = FromCarol("one");
  Poll({node_}, {m1});
  const auto chat = ChatWithCarol();
  ASSERT_TRUE(chat);
  EXPECT_EQ(RelaysOf(chat->id, m1.message_id), std::vector<std::string>{OurNodeRelayKey()});
}

TEST_F(MessageRelaysTest, TheSameMessageReadFromTwoRelaysNamesEachOnce) {
  const RelayEnvelope m1 = FromCarol("one");
  Poll({https_, node_}, {m1});
  const auto chat = ChatWithCarol();
  ASSERT_TRUE(chat);
  std::vector<std::string> relays = RelaysOf(chat->id, m1.message_id);
  std::sort(relays.begin(), relays.end());
  std::vector<std::string> expected = {RelayOriginKey(kHttpsRelay), OurNodeRelayKey()};
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(relays, expected);

  Poll({https_, node_}, {m1}); // read again from both

  relays = RelaysOf(chat->id, m1.message_id);
  std::sort(relays.begin(), relays.end());
  EXPECT_EQ(relays, expected) << "each relay once";
}

TEST_F(MessageRelaysTest, ARelayThatAcceptedOurCopyIsNotedAndTheChatRedrawn) {
  const RelayEnvelope m1 = FromCarol("one");
  Poll({https_}, {m1});
  const auto chat = ChatWithCarol();
  ASSERT_TRUE(chat);
  const int changed_before = changed_;
  RelayEnvelope sent = m1; // stands for a copy of a row in this chat, as the outbox hands it over
  sent.row_thread_id = chat->id;

  const auto hook = mesh_->CopyAcceptedHook();
  hook(sent, OurNodeRelayKey());
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());

  EXPECT_EQ(RelaysOf(chat->id, m1.message_id),
            (std::vector<std::string>{RelayOriginKey(kHttpsRelay), OurNodeRelayKey()}));
  EXPECT_GT(changed_, changed_before);

  const int changed_again = changed_;
  hook(sent, OurNodeRelayKey()); // the same relay again
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(RelaysOf(chat->id, m1.message_id).size(), 2u);
  EXPECT_EQ(changed_, changed_again) << "nothing changed: no redraw";
}

TEST_F(MessageRelaysTest, ACopyOffTheRowsOrAfterTheAppStoppedNotesNothing) {
  const RelayEnvelope m1 = FromCarol("one");
  Poll({https_}, {m1});
  const auto chat = ChatWithCarol();
  ASSERT_TRUE(chat);
  const auto hook = mesh_->CopyAcceptedHook();

  hook(m1, OurNodeRelayKey()); // no row thread: a control-lane record
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(RelaysOf(chat->id, m1.message_id).size(), 1u);

  RelayEnvelope sent = m1;
  sent.row_thread_id = chat->id;
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  mesh_.reset();
  hook(sent, OurNodeRelayKey()); // a background copy accepted after the app stopped

  EXPECT_EQ(RelaysOf(chat->id, m1.message_id).size(), 1u);
}

} // namespace
} // namespace pp::messaging
