// A message to a person with several devices, from the send to each device's own reading of it: the relay records it goes
// in (each within what a relay keeps as one), one copy for each device, and what a record taken or refused says of the
// message.
#include "messaging/hub/HubGroupMembershipMessaging.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "messaging/hub/WatchedPeerCards.h"
#include "messaging/hub/tests/OurOtherDevice.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/runtime/AppRuntime.h"
#include "conversation/GroupInviteGate.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/GroupRosterSyncFamily.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/GroupMembershipCodec.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/tests/GroupChangeTestKit.h"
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
#include "delivery/CardAhead.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/RelaySendCoordinator.h"
#include "delivery/SenderCardEntry.h"
#include "delivery/TextSpans.h"
#include "delivery/testing/InMemoryDeliveryStores.h"
#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"
#include "messaging/RelayReceivePipeline.h"
#include "messaging/testing/TestAccount.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

ByteVector Dek(const uint8_t seed) {
  return ByteVector(kDataEncryptionKeySize, seed);
}

/** Holds each that arrives until another has come too, or for a moment (nothing depends on the moment's length). */
class Meeting {
public:
  void Arrive() {
    if (!on) {
      return;
    }
    std::unique_lock lock(mu_);
    const int turn = ++came_;
    all_.notify_all();
    if (turn % 2 != 0) {
      (void)all_.wait_for(lock, std::chrono::milliseconds(20), [&] { return came_ > turn; });
    }
  }
  std::atomic<bool> on{false};

private:
  std::mutex mu_;
  std::condition_variable all_;
  int came_ = 0;
};

/** Takes what a relay takes (pp-specs contracts/relay/AMP.md): a record of at most 128 KiB; `refuses` may say no too. */
class KeepingRelay final : public IRelayClient {
public:
  /** As RelaySendCoordinator hands one over: with what goes ahead of it. */
  Roe<void> Send(const RelayEnvelope& envelope) override {
    return SendWithAhead(envelope, "https://r", [this](const RelayEnvelope& record) {
      Roe<void> answer = Answer(record);
      if (answer && on_taken) {
        on_taken(record, "https://r");
      }
      answers.Arrive();
      return answer;
    });
  }
  Roe<void> Answer(const RelayEnvelope& envelope) {
    // What the relay counts: the record as the client hands it over.
    const size_t bytes = Base64Decode(RelayWireSendRecordFromEnvelope(envelope).value().blob_b64).value().size();
    EXPECT_EQ(RelayRecordBytes(envelope), bytes);
    std::lock_guard lock(mu_);
    largest_ = std::max(largest_, bytes);
    ++asked_;
    if (down) {
      return AppError::Network(Err::Network::ConnectFailed, "connect failed");
    }
    if (bytes > 128 * 1024) {
      return AppError::Network(Err::Network::HttpRejected, "blob_b64 exceeds max size"); // as a 400 is read
    }
    if (refuses_for_good && refuses_for_good(envelope)) {
      return AppError::Network(Err::Network::HttpRejected, "refused");
    }
    if (refuses && refuses(envelope)) {
      return Error("not now");
    }
    kept_.push_back(envelope);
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

  std::vector<RelayEnvelope> Take() {
    std::lock_guard lock(mu_);
    asked_ = 0;
    largest_ = 0;
    return std::exchange(kept_, {});
  }
  size_t Asked() {
    std::lock_guard lock(mu_);
    return asked_;
  }
  size_t Largest() {
    std::lock_guard lock(mu_);
    return largest_;
  }
  std::atomic<bool> down{false};
  std::function<bool(const RelayEnvelope&)> refuses;
  std::function<bool(const RelayEnvelope&)> refuses_for_good;
  Meeting answers;
  /** Told of each record taken, as the sender tells of a relay's. */
  std::function<void(const RelayEnvelope&, const std::string&)> on_taken;

private:
  std::mutex mu_;
  std::vector<RelayEnvelope> kept_;
  std::vector<RelayEnvelope> ours_;
  int read_ = 0;
  size_t asked_ = 0;
  size_t largest_ = 0;
};

/** One of the recipient's devices, reading what its account's mailbox holds. */
class Reader {
public:
  /** `sender`: its card as this device has it; none: it learns it from what it reads. */
  Reader(const test::TestAccount& account, const test::TestDevice& device, std::optional<AccountCard> sender)
      : kept_(std::move(sender)),
        psk_(store_),
        roster_(store_),
        pipeline_(
            store_,
            [this](const std::string& id) {
              return kept_ && kept_->keys.account_id == id ? kept_ : std::optional<AccountCard>();
            },
            psk_,
            LocalKeys{[id = account.account_id]() -> Roe<std::string> { return id; },
                      [kem = account.kem_private]() -> Roe<ByteVector> { return kem; },
                      [id = device.peer_id]() -> Roe<std::string> { return id; },
                      [kem = device.kem_private]() -> Roe<ByteVector> { return kem; }},
            roster_),
        account_(account.account_id) {
    EXPECT_TRUE(psk_.SetDek(Dek(5)) && store_.SetDek(Dek(5)));
    EXPECT_TRUE(store_.ListThreads());
    pipeline_.SetOnSenderCard([this](const AccountCard& card) { kept_ = card; });
    pipeline_.SetOnUnknownSenderDevice(
        [this](const std::string&, const std::string& device, int64_t) { cards_asked_of.push_back(device); });
  }
  const std::optional<AccountCard>& SendersCard() const { return kept_; }

  /** Of `group_id`, with `owner`. */
  void BelongsTo(const std::string& group_id, const std::string& owner) {
    EXPECT_TRUE(roster_.UpsertMetadata({.group_id = group_id, .owner_identity = owner, .title = "g"}));
    EXPECT_TRUE(roster_.UpsertMember(group_id, {.member_identity = owner, .role = MemberRole::Owner}));
    EXPECT_TRUE(roster_.UpsertMember(group_id, {.member_identity = account_}));
    const auto thread = store_.FindOrCreateGroupThread(group_id, "g", {});
    ASSERT_TRUE(thread);
    EXPECT_TRUE(roster_.UpsertGroupTarget(group_id, thread->id, 1, 1));
  }

  void Reads(const std::vector<RelayEnvelope>& records) {
    for (const RelayEnvelope& record : records) {
      const RelayWireSendRecord sent = RelayWireSendRecordFromEnvelope(record).value();
      const RelayEnvelope came = RelayEnvelopeFromInboundRecord({.sender_account_id = sent.sender_account_id,
                                                                 .stream_id = sent.stream_id,
                                                                 .index_key = sent.index_key,
                                                                 .blob_b64 = sent.blob_b64})
                                     .value();
      const RelayReceiveOutcome outcome = pipeline_.ProcessEnvelope(came, account_);
      taken += outcome.persisted ? 1 : 0;
      quiet += outcome.decision == IngestDecision::SilentDiscard ? 1 : 0;
      twice += outcome.decision == IngestDecision::BenignDuplicate ? 1 : 0;
      if (outcome.catch_up_group_id) {
        behind_in = outcome.catch_up_group_id;
      }
    }
  }
  /** Asks for `group_id`'s members, as a device that saw it is behind does, and takes the answer in. */
  group_roster_sync_codec::RosterRequest AsksForTheRosterOf(const std::string& group_id) {
    if (!roster_answers_) {
      roster_answers_.emplace();
      roster_answers_->Bind(MakeGroupRosterSyncFamily(
          roster_, [this]() { return std::optional<std::string>(account_); }, [](const auto&, const auto&) {}));
      pipeline_.SetSystemControls(&*roster_answers_);
    }
    return group_roster_sync::BeginCatchUp(roster_, group_id, util::NowUnixMs(), "").value().value();
  }
  /** The epoch of the owner's statement it holds. */
  uint64_t StatementOf(const std::string& group_id) {
    return group_roster_sync::CopyState(roster_, group_id).statement_epoch;
  }
  std::vector<std::string> Texts() {
    std::vector<std::string> texts;
    const auto threads = store_.ListThreads().value();
    for (const Thread& thread : threads) {
      const auto rows = store_.GetMessages(thread.id).value();
      for (const ThreadMessage& row : rows) {
        texts.push_back(row.text);
      }
    }
    return texts;
  }
  /** The rows of `group_id`'s chat. */
  std::vector<ThreadMessage> RowsOf(const std::string& group_id) {
    return store_.GetMessages((*store_.FindGroupThread(group_id))->id).value();
  }
  void SetSystemControls(const SystemControlRegistry& controls) { pipeline_.SetSystemControls(&controls); }
  int taken = 0;
  int quiet = 0;
  int twice = 0;
  /** The devices it asked for their account's card. */
  std::vector<std::string> cards_asked_of;
  /** The group a copy showed it is behind in. */
  std::optional<std::string> behind_in;

private:
  std::optional<SystemControlRegistry> roster_answers_;
  std::optional<AccountCard> kept_;
  InMemoryConversationStore store_;
  InMemoryPeerSessions psk_;
  InMemoryGroupRosterStore roster_;
  RelayReceivePipeline pipeline_;
  std::string account_;
};

/** Its rows' reads meet, when asked to: two outcomes that may both read a row before either marks it do. */
class MeetingStore final : public InMemoryConversationStore {
public:
  Roe<std::optional<ThreadMessage>> GetMessage(const std::string& thread_id,
                                               const std::string& message_id) const override {
    auto row = InMemoryConversationStore::GetMessage(thread_id, message_id);
    reads.Arrive();
    return row;
  }
  mutable Meeting reads;
};

class RelayRecordsTest : public ::testing::Test {
protected:
  RelayRecordsTest()
      : dir_(std::filesystem::temp_directory_path() / ("pp_relay_records_" + util::GenerateUuid())),
        identity_(dir_.string(), "test"),
        psk_(store_),
        roster_(store_),
        contacts_(dir_.string()),
        shadows_(directory_),
        labels_(contacts_, PeerDisplaySourcesFrom(shadows_)),
        inbox_(store_, contacts_, labels_, &shadows_),
        watched_(card_rows_),
        cards_(watched_),
        keys_(signing_, kem_, cards_, directory_) {}

  void SetUp() override {
    EnsureSodiumInit();
    std::filesystem::create_directories(dir_);
    AppRuntime::Initialize(AppRuntimeConfig{});
    ASSERT_TRUE(identity_.SetDek(Dek(3)) && psk_.SetDek(Dek(3)) && store_.SetDek(Dek(3)));
    ASSERT_TRUE(identity_.LoadOrCreate());
    relay_ = std::make_shared<KeepingRelay>();
    StartMessaging();
  }
  /** The messaging of one run of the app, on the stores of the runs before it. */
  void StartMessaging() {
    mesh_ =
        std::make_unique<MeshDeliveryOrchestrator>(store_, contacts_, identity_, relay_, inbox_, keys_, psk_, roster_);
    mesh_->SetControlLaneSeen(&lane_seen_);
    mesh_->SetProfileDataDir(dir_.string());
    mesh_->SetRelayClients(MeshDeliveryOrchestrator::RelayClients{
        .preferred = relay_, .history = relay_, .sender = relay_.get(), .inboxes = {RelayInbox{"https://r", relay_}}});
  }

  /** What goes out goes by the real sender: to `relay_`, and for `peer` to a node relay of theirs as well. */
  void UseNodeRelayOf(const std::string& peer) {
    sender_.SetOurRelays({{"https://r", relay_}});
    sender_.SetAmpClients([this](const AmpRelay&) -> std::shared_ptr<IRelayClient> { return node_relay_; });
    RelayRoutes routes;
    routes.amp_relays_of = [peer](const std::string& account) {
      return account == peer ? std::vector<AmpRelay>{{.relay_id = test::RelayIdOf(1)}} : std::vector<AmpRelay>{};
    };
    routes.grant_held = [peer](const std::string& account) { return account == peer; };
    sender_.SetRoutes(std::move(routes));
    mesh_->SetRelayClients(MeshDeliveryOrchestrator::RelayClients{
        .preferred = relay_, .history = relay_, .sender = &sender_, .inboxes = {RelayInbox{"https://r", relay_}}});
  }

  void TearDown() override {
    (void)AppRuntime::DrainWorkersThenUI();
    watched_.Watch(nullptr, nullptr);
    mesh_.reset();
    AppRuntime::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  /** Our account's list with `devices` devices, this one among them: its card rides every session's opener. */
  void WeHave(const size_t devices) {
    AccountCard card = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
    for (size_t n = card.devices.size(); n < devices; ++n) {
      card.devices.push_back(test::NamedDevice("ours-" + std::to_string(n)).Entry());
    }
    if (devices == kMaxAccountCardDevices) {
      MakeLargest(card);
    }
    card.issued_at += 1;
    const AccountCard signed_card =
        SignAccountCard(card, [this](const auto& bytes) { return identity_.SignAccountBytes(bytes); }).value();
    const auto learned = mesh_->OwnAccountCards().Learn(signed_card, util::NowUnixMs());
    ASSERT_TRUE(learned) << learned.error().message;
    (void)mesh_->OwnAccountCards().SetRelays(card.relays);
    const AccountCard now = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
    ASSERT_EQ(now.devices.size(), devices);
    if (devices == kMaxAccountCardDevices) {
      ASSERT_GT(DumpJson(AccountCardToJson(now)).size(), 40u * 1024);
      ASSERT_EQ(now.ext.EntriesBytes(), pp::ExtArea::kMaxEntriesBytes) << "the largest card is the one that rides";
    }
  }

  /** The rest of the largest card: the most relays, long origins, a long name, a full extension area. */
  static void MakeLargest(AccountCard& card) {
    card.nickname = std::string(512, 'n');
    card.relays.clear();
    for (size_t n = 0; n < kMaxAccountCardRelays; ++n) {
      card.relays.push_back({.origin = "https://" + std::string(kMaxCardRelayOriginBytes - 9, 'r') + std::to_string(n),
                             .relay_id = test::RelayIdOf(static_cast<uint8_t>(n + 1))});
    }
    const size_t room = pp::ExtArea::kMaxEntriesBytes - card.ext.EntriesBytes() - pp::ExtArea::kEntryHeaderBytes;
    std::vector<pp::ExtArea::Entry> entries = card.ext.entries();
    entries.push_back({.type = 0x7000, .value = ByteVector(room, 1)});
    card.ext = pp::ExtArea::FromEntries(std::move(entries)).value();
  }

  struct Peer {
    test::TestAccount account = test::TestAccount::Make();
    std::vector<const test::TestDevice*> devices;
  };
  Peer Someone(const size_t devices) {
    Peer peer = Stranger(devices);
    Learn(peer);
    return peer;
  }
  /** Someone whose card this device has not. */
  static Peer Stranger(const size_t devices) {
    Peer peer;
    for (size_t n = 0; n < devices; ++n) {
      peer.devices.push_back(&test::NamedDevice("theirs-" + std::to_string(n)));
    }
    return peer;
  }
  void Learn(const Peer& peer) {
    AccountCard card{.keys = peer.account.Card(), .nickname = "peer", .issued_at = 1000};
    for (const test::TestDevice* device : peer.devices) {
      card.devices.push_back(device->Entry());
    }
    const AccountCard signed_card =
        SignAccountCard(card, [&peer](const ByteVector& bytes) { return peer.account.Sign(bytes); }).value();
    EXPECT_TRUE(keys_.AddAccountCard(signed_card, util::NowUnixMs(), "test"));
  }
  /** What the members miss is kept in `missed_`, and a new card is seen, as the hub wires it. */
  void KeepWhatIsMissed() {
    mesh_->KeepMissedCopies(&missed_);
    relay_->on_taken = mesh_->CopyAcceptedHook();
    watched_.Watch([this](const std::string& account) { return mesh_->Late()->WaitsFor(account); },
                   [this](const std::string& account) { mesh_->Late()->CardChanged(account); });
  }

  /** Our other device deletes our message `id` of `chat` for everyone, and this one hears of it. */
  void DeleteOnOurOtherDevice(const std::string& chat, const std::string& id, const SentCopyTarget& target) {
    relay_->Put(test::DeletedOnOurOtherDevice(identity_, test::NamedDevice("ours-1"), id, target));
    mesh_->SyncInboxFromWake(true);
    const auto deleted = [&] { return store_.GetMessage(chat, id).value()->content_type == ChatContentType::Deleted; };
    for (int n = 0; n < 10'000 && !deleted(); ++n) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(deleted());
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  }
  /** The messages the relay took by the end of the next syncs, each with whom it is for. */
  std::set<std::pair<std::string, std::string>> TakenInTheNextSyncs() {
    for (int sync = 0; sync < 3; ++sync) {
      mesh_->SyncInboxFromWake(true);
      EXPECT_TRUE(AppRuntime::DrainWorkersThenUI());
      EXPECT_TRUE(AppRuntime::DrainWorkersThenUI());
    }
    std::set<std::pair<std::string, std::string>> taken;
    for (const RelayEnvelope& record : relay_->Take()) {
      taken.emplace(record.message_id, record.recipient_account_id.value_or(""));
    }
    return taken;
  }

  std::string ChatWith(const Peer& peer) {
    return store_
        .FindOrCreateDirectThread({.peer_identity_kind = "account",
                                   .peer_identity_value = peer.account.account_id,
                                   .channel = ThreadChannel::E2ePublic},
                                  "", "peer")
        .value()
        .id;
  }

  /** A group of ours with `peers`, and its chat. */
  std::string GroupOf(const std::vector<const Peer*>& peers) {
    const std::string me = identity_.Get()->account_id;
    EXPECT_TRUE(roster_.UpsertMetadata({.group_id = "group:g", .owner_identity = me, .title = "g", .roster_epoch = 1}));
    EXPECT_TRUE(roster_.UpsertMember("group:g", {.member_identity = me, .role = MemberRole::Owner}));
    for (const Peer* peer : peers) {
      EXPECT_TRUE(roster_.UpsertMember("group:g", {.member_identity = peer->account.account_id}));
    }
    return store_.FindOrCreateGroupThread("group:g", "g", {})->id;
  }

  static SendRelayOptions Detail(const size_t bytes) {
    SendRelayOptions options;
    options.content_type = ChatContentType::System;
    options.generation = "system";
    Object payload;
    payload.set("control_type", "member_joined");
    payload.set("detail", std::string(bytes, 'x'));
    options.payload_json = DumpJson(payload);
    return options;
  }

  /** Until the relay was asked `records` times and nothing of the message but a retry is left. */
  void Settle(const size_t records) {
    for (int n = 0; n < 10'000 && relay_->Asked() < records; ++n) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(relay_->Asked(), records);
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    ASSERT_EQ(relay_->Asked(), records) << "and no more";
  }

  /** Each device of `peer` reads every record of `records`: its own copy once, the others in silence. */
  void ExpectEachDeviceReadsItOnce(const Peer& peer, const std::vector<RelayEnvelope>& records,
                                   const std::string& text) {
    const AccountCard ours = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
    for (const test::TestDevice* device : peer.devices) {
      Reader reader(peer.account, *device, ours);
      reader.Reads(records);
      EXPECT_EQ(reader.taken, 1);
      EXPECT_EQ(reader.quiet, static_cast<int>(records.size()) - 1) << "the others' copies";
      reader.Reads(records); // the mailbox read again
      EXPECT_EQ(reader.taken, 1);
      EXPECT_EQ(reader.Texts(), std::vector<std::string>{text});
    }
  }

  MessageDelivery DeliveryOf(const std::string& chat, const std::string& id) {
    return store_.GetMessage(chat, id).value().value().delivery;
  }

  std::filesystem::path dir_;
  MeetingStore store_;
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
  WatchedPeerCards watched_;
  GroupMissedMemory missed_;
  InMemoryControlLaneSeenStore lane_seen_;
  PeerCards cards_;
  AccountKeyResolver keys_;
  std::shared_ptr<KeepingRelay> relay_;
  std::shared_ptr<KeepingRelay> node_relay_ = std::make_shared<KeepingRelay>();
  RelaySendCoordinator sender_; // UseNodeRelayOf
  std::unique_ptr<MeshDeliveryOrchestrator> mesh_;
};

TEST_F(RelayRecordsTest, WhatFitsOneRecordGoesInOne) {
  const Peer peer = Someone(3);
  const std::string chat = ChatWith(peer);
  ASSERT_TRUE(mesh_->SendUserMessage(chat, "hello"));
  Settle(1);
  const std::vector<RelayEnvelope> records = relay_->Take();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().body.e2e.copies.size(), 3u);
  ExpectEachDeviceReadsItOnce(peer, records, "hello");
}

TEST_F(RelayRecordsTest, ACopyAtItsMostFitsARecordForAnyNumberOfDevices) {
  const std::string text(kMaxSentTextBytes, '"'); // nothing grows by being written as JSON
  for (const size_t ours : {size_t{1}, kMaxAccountCardDevices}) {
    WeHave(ours);
    for (size_t theirs = 1; theirs <= kMaxAccountCardDevices; ++theirs) {
      SCOPED_TRACE(std::to_string(ours) + " of ours, " + std::to_string(theirs) + " of theirs");
      const Peer peer = Someone(theirs);
      const std::string chat = ChatWith(peer);
      const auto sent = mesh_->SendUserMessage(chat, text);
      ASSERT_TRUE(sent) << sent.error().message;
      Settle(theirs);
      EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Relayed);
      ExpectEachDeviceReadsItOnce(peer, relay_->Take(), text);
      // As much as a copy may carry of anything else.
      const std::string line = "line";
      const auto detail = Detail(kMaxCopyPlaintextBytes);
      ASSERT_TRUE(mesh_->SendUserMessage(chat, line, detail));
      Settle(theirs);
      EXPECT_EQ(relay_->Take().size(), theirs) << "each record was one the relay takes";
    }
  }
}

// The bound beside the card we have: from the smallest there is, one device and no more, to the largest (WeHave).
TEST_F(RelayRecordsTest, ACopyAtItsMostBesideOurOwnCardFitsARecord) {
  for (const size_t ours : {size_t{1}, size_t{3}, kMaxAccountCardDevices}) {
    WeHave(ours);
    const size_t card = DumpJson(AccountCardToJson(mesh_->OwnAccountCards().Card(util::NowUnixMs()).value())).size();
    const size_t most = MaxCopyPlaintextBytes(card);
    EXPECT_GE(most, kMaxCopyPlaintextBytes);
    if (ours == 1) {
      EXPECT_LT(card, 18u * 1024);
    } else if (ours == kMaxAccountCardDevices) {
      EXPECT_GT(card, 40u * 1024);
    }
    const Peer peer = Someone(2);
    ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "line", Detail(most)));
    Settle(2);
    EXPECT_EQ(relay_->Take().size(), 2u) << ours << " devices, " << most << " bytes";
  }
}

// Every way an envelope of ours is signed: a chat's message, a group's, a control message, and a copy sent again of each.
TEST_F(RelayRecordsTest, EveryEnvelopeNamesOurNewestCardInWhatIsSigned) {
  WeHave(2);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(2);
  const Peer other = Someone(1);
  const auto expect_named = [this](const std::string& way, const size_t records) {
    SCOPED_TRACE(way);
    Settle(records);
    const AccountCard ours = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
    const std::string key =
        FindCardDevice(ours, mesh_->OwnAccountCards().DevicePeerId().value())->signing_public_key_b64;
    for (const RelayEnvelope& record : relay_->Take()) {
      EXPECT_EQ(SenderCardOf(record.ext), std::optional<int64_t>(ours.issued_at));
      EXPECT_TRUE(EnvelopeSigner::Receive(record, key).accepted());
    }
  };
  const auto direct = mesh_->SendUserMessage(ChatWith(peer), "direct");
  ASSERT_TRUE(direct);
  expect_named("a chat's", 1);
  const auto group = mesh_->SendGroupMessage(GroupOf({&peer, &other}), "group");
  ASSERT_TRUE(group);
  expect_named("a group's", 2);
  ThreadMessage control;
  control.id = util::GenerateUuid();
  control.text = "Group members";
  control.content_type = ChatContentType::System;
  Object payload;
  payload.set("control_type", "group_roster_reply");
  payload.set("detail", "{}");
  control.payload_json = DumpJson(payload);
  control.timestamp = util::NowUnixMs();
  ASSERT_TRUE(mesh_->SendControl(peer.account.account_id, control));
  expect_named("the control lane's", 1);
  for (const std::string& group_id : {std::string(), std::string("group:g")}) {
    mesh_->AnswerCopyAsk({.message_id = group_id.empty() ? direct->id : group->id,
                          .group_id = group_id,
                          .to_device = self,
                          .from_device = peer.devices[0]->peer_id},
                         peer.account.account_id);
    expect_named(group_id.empty() ? "a chat's again" : "a group's again", 1);
  }
}

// The entry is part of the record the relay counts: the largest text whose two copies share a record leaves no room for
// it beside them, and the next one goes in two.
TEST_F(RelayRecordsTest, ARecordIsCountedWithTheCardItNames) {
  WeHave(1);
  const Peer peer = Someone(2);
  const std::string chat = ChatWith(peer);
  const auto records_of = [&](const size_t bytes) {
    const auto sent = mesh_->SendUserMessage(chat, std::string(bytes, 'a'));
    EXPECT_TRUE(sent);
    for (int n = 0; n < 10'000 && DeliveryOf(chat, sent->id) != MessageDelivery::Relayed; ++n) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Relayed) << bytes << " bytes";
    EXPECT_TRUE(AppRuntime::DrainWorkersThenUI());
    return relay_->Take();
  };
  size_t one = 1'000;
  size_t two = kMaxSentTextBytes;
  ASSERT_EQ(records_of(one).size(), 1u);
  ASSERT_EQ(records_of(two).size(), 2u);
  while (two - one > 1) {
    const size_t middle = (one + two) / 2;
    (records_of(middle).size() == 1 ? one : two) = middle;
  }
  const std::vector<RelayEnvelope> largest = records_of(one);
  ASSERT_EQ(largest.size(), 1u);
  EXPECT_TRUE(SenderCardOf(largest.front().ext));
  EXPECT_LE(RelayRecordBytes(largest.front()), kMaxRelayRecordBytes);
  RelayEnvelope without = largest.front();
  without.ext = {};
  EXPECT_GT(RelayRecordBytes(largest.front()) - RelayRecordBytes(without), 16u);
  EXPECT_GT(RelayRecordBytes(largest.front()), kMaxRelayRecordBytes - 16) << "two copies grow by eight bytes at a time";
}

TEST_F(RelayRecordsTest, CopiesThatFitTogetherShareARecord) {
  const Peer peer = Someone(5);
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), std::string(30 * 1024, 'a')));
  Settle(3);
  size_t copies = 0;
  const std::vector<RelayEnvelope> records = relay_->Take();
  ASSERT_EQ(records.size(), 3u);
  for (const RelayEnvelope& record : records) {
    copies += record.body.e2e.copies.empty() ? 1 : record.body.e2e.copies.size();
  }
  EXPECT_EQ(copies, 5u);
  ExpectEachDeviceReadsItOnce(peer, records, std::string(30 * 1024, 'a'));
}

TEST_F(RelayRecordsTest, OneRecordTakenIsDeliveredAndOnlyTheRefusedOneGoesAgain) {
  const Peer peer = Someone(3);
  const std::string chat = ChatWith(peer);
  const std::string text(kMaxSentTextBytes, 'a');
  std::vector<DeliveryNotice> notices;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice& notice) { notices.push_back(notice); });
  relay_->refuses = [&peer](const RelayEnvelope& record) {
    return record.recipient_device == peer.devices[1]->peer_id;
  };
  const auto sent = mesh_->SendUserMessage(chat, text);
  ASSERT_TRUE(sent);
  Settle(3);
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Relayed) << "as when one device's link took it";
  EXPECT_TRUE(notices.empty());
  std::vector<RelayEnvelope> records = relay_->Take();
  EXPECT_EQ(records.size(), 2u);

  relay_->refuses = nullptr;
  mesh_->SyncInboxFromWake(true); // the outbox tries again when the inbox is synced
  Settle(1);
  const std::vector<RelayEnvelope> again = relay_->Take();
  ASSERT_EQ(again.size(), 1u);
  EXPECT_EQ(again.front().recipient_device, peer.devices[1]->peer_id) << "the one record, not the message";
  records.insert(records.end(), again.begin(), again.end());
  ExpectEachDeviceReadsItOnce(peer, records, text);
}

// A copy larger than a record is refused for good: the message ends as failed, once, and holds nothing up.
TEST_F(RelayRecordsTest, ACopyLargerThanARecordFailsAndIsNotSentAgain) {
  const Peer peer = Someone(2);
  const std::string chat = ChatWith(peer);
  std::vector<DeliveryNotice> notices;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice& notice) { notices.push_back(notice); });
  const auto sent = mesh_->SendUserMessage(chat, "line", Detail(100 * 1024));
  ASSERT_TRUE(sent) << sent.error().message;
  Settle(2);
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Failed);
  EXPECT_EQ(notices.size(), 1u);
  mesh_->SyncInboxFromWake(true);
  ASSERT_TRUE(mesh_->SendUserMessage(chat, "next"));
  Settle(3); // the next one alone
  const std::vector<RelayEnvelope> records = relay_->Take();
  ASSERT_EQ(records.size(), 1u);
  ExpectEachDeviceReadsItOnce(peer, records, "next");
}

// Its records taken at the same moment: the two outcomes read the row together, and one of them is the first.
TEST_F(RelayRecordsTest, AMessageWhoseRecordsAreTakenTogetherIsDeliveredOnce) {
  WeHave(2);
  const Peer peer = Someone(2);
  const std::string chat = ChatWith(peer);
  std::mutex mu;
  std::map<std::string, int> mirrored;
  mesh_->SetOnMirrorForTest([&](const ThreadMessage& message, const SentCopyTarget&) {
    std::lock_guard lock(mu);
    ++mirrored[message.id];
  });
  relay_->answers.on = true;
  store_.reads.on = true;
  const auto sent = mesh_->SendUserMessage(chat, std::string(kMaxSentTextBytes, 'a'));
  ASSERT_TRUE(sent) << sent.error().message;
  for (int n = 0; n < 10'000 && relay_->Asked() < 2; ++n) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Relayed);
  std::lock_guard lock(mu);
  EXPECT_EQ(mirrored[sent->id], 1) << "our other device gets its copy once";
}

// The same in a group: that member is missed and the sender is told; the others have it.
TEST_F(RelayRecordsTest, AGroupMemberWhoseRecordsAreRefusedForGoodIsMissed) {
  const Peer near = Someone(1);
  const Peer far = Someone(2);
  const std::string chat = GroupOf({&near, &far});
  std::vector<DeliveryNotice> notices;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice& notice) { notices.push_back(notice); });
  relay_->refuses_for_good = [&far](const RelayEnvelope& record) {
    return record.recipient_account_id == far.account.account_id;
  };
  const auto sent = mesh_->SendGroupMessage(chat, std::string(kMaxSentTextBytes, 'a'));
  ASSERT_TRUE(sent);
  Settle(3);
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Relayed);
  ASSERT_FALSE(notices.empty());
  EXPECT_EQ(notices.front().kind, DeliveryNotice::Kind::GroupMembersMissed);
  mesh_->SyncInboxFromWake(true);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_->Asked(), 3u) << "not sent again";
  EXPECT_EQ(relay_->Take().size(), 1u);
}

TEST_F(RelayRecordsTest, ALaterMessageDoesNotOvertakeARecordThatWaits) {
  const Peer peer = Someone(2);
  const std::string chat = ChatWith(peer);
  relay_->refuses = [&peer](const RelayEnvelope& record) {
    return record.recipient_device == peer.devices[1]->peer_id;
  };
  ASSERT_TRUE(mesh_->SendUserMessage(chat, std::string(kMaxSentTextBytes, 'a')));
  Settle(2);
  ASSERT_TRUE(mesh_->SendUserMessage(chat, "second"));
  Settle(2); // it waits
  relay_->refuses = nullptr;
  mesh_->SyncInboxFromWake(true);
  Settle(4);
  const std::vector<RelayEnvelope> records = relay_->Take();
  Reader reader(peer.account, *peer.devices[1], mesh_->OwnAccountCards().Card(util::NowUnixMs()).value());
  reader.Reads(records);
  EXPECT_EQ(reader.Texts(), (std::vector<std::string>{std::string(kMaxSentTextBytes, 'a'), "second"}));
}

TEST_F(RelayRecordsTest, AGroupMembersCopiesAreSplitTheSameWay) {
  const std::vector<Peer> peers = {Someone(1), Someone(5)};
  const std::string chat = GroupOf({&peers[0], &peers[1]});
  const std::string text(kMaxSentTextBytes, 'a');
  const auto sent = mesh_->SendGroupMessage(chat, text);
  ASSERT_TRUE(sent) << sent.error().message;
  Settle(1 + 5);
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Relayed);
  std::map<std::string, std::set<std::string>> devices;
  const std::vector<RelayEnvelope> records = relay_->Take();
  for (const RelayEnvelope& record : records) {
    EXPECT_TRUE(devices[*record.recipient_account_id].insert(record.recipient_device).second) << "each once";
  }
  for (const Peer& peer : peers) {
    EXPECT_EQ(devices[peer.account.account_id].size(), peer.devices.size());
  }
}

// A group's messages to a member need not come in the order they were sent: each is taken in once.
TEST_F(RelayRecordsTest, AGroupMemberTakesItsMessagesInWhateverOrderTheyCome) {
  const Peer peer = Someone(1);
  const std::string chat = GroupOf({&peer});
  const std::vector<std::string> texts = {"one", "two", "three", "four"};
  std::vector<RelayEnvelope> records;
  for (const std::string& text : texts) {
    ASSERT_TRUE(mesh_->SendGroupMessage(chat, text));
    Settle(1);
    const std::vector<RelayEnvelope> taken = relay_->Take();
    ASSERT_EQ(taken.size(), 1u);
    records.push_back(taken.front());
  }
  const AccountCard ours = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
  std::vector<size_t> order = {0, 1, 2, 3};
  do {
    SCOPED_TRACE(testing::PrintToString(order));
    Reader reader(peer.account, *peer.devices[0], ours);
    reader.BelongsTo("group:g", ours.keys.account_id);
    std::vector<std::string> expected;
    for (const size_t at : order) {
      reader.Reads({records[at]});
      expected.push_back(texts[at]);
    }
    reader.Reads(records);
    EXPECT_EQ(reader.Texts(), expected);
    EXPECT_EQ(reader.taken, 4);
    EXPECT_EQ(reader.twice, 4);
  } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(RelayRecordsTest, TheControlLanesCopiesAreSplitTheSameWay) {
  const Peer peer = Someone(4);
  ThreadMessage control;
  control.id = util::GenerateUuid();
  control.text = "Group members";
  control.content_type = ChatContentType::System;
  Object payload;
  payload.set("control_type", "group_roster_reply");
  payload.set("detail", std::string(60 * 1024, 'x'));
  control.payload_json = DumpJson(payload);
  control.timestamp = util::NowUnixMs();
  ASSERT_TRUE(mesh_->SendControl(peer.account.account_id, control));
  Settle(4);
  std::set<std::string> devices;
  const std::vector<RelayEnvelope> records = relay_->Take();
  for (const RelayEnvelope& record : records) {
    EXPECT_EQ(record.message_id, control.id);
    devices.insert(record.recipient_device);
  }
  EXPECT_EQ(devices.size(), 4u);
}

TEST_F(RelayRecordsTest, ATextOverTheMostIsRefusedBeforeAnythingIsWritten) {
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  const std::string text = "@peer " + std::string(kMaxSentTextBytes, 'a');
  SendRelayOptions mention;
  mention.payload_json =
      delivery::text_spans::ToPayloadJson(text, {{.kind = static_cast<uint8_t>(delivery::TextSpanKind::Mention),
                                                  .start = 0,
                                                  .end = 5,
                                                  .account_id = peer.account.account_id}});
  EXPECT_FALSE(mesh_->SendUserMessage(chat, text));
  EXPECT_FALSE(mesh_->SendUserMessage(chat, text, mention));
  EXPECT_TRUE(store_.GetMessages(chat)->empty());
}

// Someone's contact shared in a chat carries their whole signed card: here the largest there is.
TEST_F(RelayRecordsTest, TheLargestCardSharedAsAContactReachesEveryDevice) {
  WeHave(kMaxAccountCardDevices);
  const test::TestAccount friend_ = test::TestAccount::Make();
  AccountCard card{.keys = friend_.Card(), .issued_at = 1000};
  for (size_t n = 0; n < kMaxAccountCardDevices; ++n) {
    card.devices.push_back(test::NamedDevice("friends-" + std::to_string(n)).Entry());
  }
  MakeLargest(card);
  const AccountCard shared =
      SignAccountCard(card, [&friend_](const ByteVector& bytes) { return friend_.Sign(bytes); }).value();
  SendRelayOptions options;
  options.content_type = ChatContentType::ContactCard;
  options.payload_json = ChatPayloadCodec::ContactCardFieldsToJson(
      {.display_name = card.nickname, .card_json = DumpJson(AccountCardToJson(shared))});
  const Peer peer = Someone(kMaxAccountCardDevices);
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), card.nickname, options));
  Settle(kMaxAccountCardDevices);
  ExpectEachDeviceReadsItOnce(peer, relay_->Take(), card.nickname);
}

// The same words back as an edit, at their most, from the send to the reader's row.
TEST_F(RelayRecordsTest, AnEditOfTheLongestTextReachesEveryDevice) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(3);
  const std::string chat = ChatWith(peer);
  const auto sent = mesh_->SendUserMessage(chat, "first");
  ASSERT_TRUE(sent);
  Settle(1);
  std::vector<RelayEnvelope> records = relay_->Take();
  const std::string text(kMaxSentTextBytes, 'b');
  ASSERT_TRUE(mesh_->SendEdit(chat, sent->id, text, util::GenerateUuid(), util::NowUnixMs()));
  Settle(3);
  const std::vector<RelayEnvelope> edits = relay_->Take();
  records.insert(records.end(), edits.begin(), edits.end());
  for (const test::TestDevice* device : peer.devices) {
    Reader reader(peer.account, *device, mesh_->OwnAccountCards().Card(util::NowUnixMs()).value());
    reader.Reads(records);
    const std::vector<std::string> texts = reader.Texts();
    EXPECT_NE(std::find(texts.begin(), texts.end(), text), texts.end());
    EXPECT_EQ(std::count(texts.begin(), texts.end(), "first"), 0);
  }
}

// A member whose card this device has not misses a group's messages; when the card comes, from anywhere, they go.
TEST_F(RelayRecordsTest, WhatAMemberMissedForWantOfTheirCardReachesTheirDevicesOnceItIsKnown) {
  KeepWhatIsMissed();
  const Peer near = Someone(1);
  const Peer far = Stranger(2);
  const std::string chat = GroupOf({&near, &far});
  std::vector<DeliveryNotice> notices;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice& notice) { notices.push_back(notice); });
  const auto first = mesh_->SendGroupMessage(chat, "first");
  ASSERT_TRUE(first) << first.error().message;
  Settle(1);
  const auto second = mesh_->SendGroupMessage(chat, std::string(kMaxSentTextBytes, 'b'));
  ASSERT_TRUE(second);
  Settle(2);
  ASSERT_TRUE(mesh_->SendReaction(chat, first->id, "👍"));
  Settle(3);
  (void)relay_->Take();
  EXPECT_EQ(missed_.ListFor(far.account.account_id)->size(), 2u) << "a reaction is not kept";
  const size_t told = notices.size();
  EXPECT_EQ(told, 3u);

  Learn(far);
  Settle(3); // one record for the first, two for the long one
  const std::vector<RelayEnvelope> late = relay_->Take();
  ASSERT_EQ(late.size(), 3u);
  for (const RelayEnvelope& record : late) {
    EXPECT_EQ(record.recipient_account_id, far.account.account_id);
    EXPECT_FALSE(record.relay_wake_urgent) << "nobody is woken";
  }
  EXPECT_EQ(late.front().message_id, first->id);
  EXPECT_TRUE(late[0].body.e2e.sender_card);
  EXPECT_FALSE(late[1].body.e2e.sender_card) << "the first has shown it";
  EXPECT_FALSE(late[2].body.e2e.sender_card);
  EXPECT_TRUE(late[1].body.e2e.sender_card_at) << "which one it is stays said";
  EXPECT_EQ(late.front().timestamp, first->timestamp) << "its own time";
  EXPECT_TRUE(missed_.ListFor(far.account.account_id)->empty());
  EXPECT_EQ(notices.size(), told);
  const AccountCard ours = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
  for (const test::TestDevice* device : far.devices) {
    Reader reader(far.account, *device, ours);
    reader.BelongsTo("group:g", ours.keys.account_id);
    reader.Reads(late);
    EXPECT_EQ(reader.Texts(), (std::vector<std::string>{"first", std::string(kMaxSentTextBytes, 'b')}));
  }

  // From now on they are a member as any: nothing more is late.
  ASSERT_TRUE(mesh_->SendGroupMessage(chat, "third"));
  Settle(2);
  EXPECT_TRUE(missed_.ListFor(far.account.account_id)->empty());
}

// A transaction told of in the chat, days late: a line with its own time, and nothing an app acts on.
TEST_F(RelayRecordsTest, ATransactionsLineThatComesDaysLateIsOnlyThatLine) {
  KeepWhatIsMissed();
  const Peer near = Someone(1);
  const Peer far = Stranger(1);
  const std::string chat = GroupOf({&near, &far});
  SendRelayOptions options;
  options.content_type = ChatContentType::CryptoTx;
  options.payload_json =
      R"({"chain_id":"1","asset":"ETH","amount":"0.5","direction":"out","tx_hash":"0xabc","status":"pending","to_address":"0xdef"})";
  const auto sent = mesh_->SendGroupMessage(chat, "Sent 0.5 ETH", options);
  ASSERT_TRUE(sent) << sent.error().message;
  Settle(1);
  (void)relay_->Take();
  // Six days ago, as this device's rows have it.
  const int64_t then = util::NowUnixMs() - (6LL * 24 * 60 * 60 * 1000);
  ThreadMessage row = **store_.GetMessage(chat, sent->id);
  row.thread_id = chat;
  row.timestamp = then;
  ASSERT_TRUE(store_.UpdateMessage(row));
  GroupMissedCopy missed = missed_.ListFor(far.account.account_id)->front();
  ASSERT_TRUE(missed_.Forget(missed));
  missed.sent_at = then;
  ASSERT_TRUE(missed_.Put(missed));

  Learn(far);
  Settle(1);
  const std::vector<RelayEnvelope> late = relay_->Take();
  const AccountCard ours = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
  Reader reader(far.account, *far.devices.front(), ours);
  reader.BelongsTo("group:g", ours.keys.account_id);
  int acted = 0;
  SystemControlRegistry controls; // every family an app could bind
  SystemControlFamily any;
  any.name = "any";
  any.owns = [&acted](const ThreadMessage&) { return ++acted > 0; };
  any.apply = [](ThreadMessage&, const SystemControlContext&) -> Roe<void> { return {}; };
  controls.Bind(std::move(any));
  reader.SetSystemControls(controls);
  reader.Reads(late);
  reader.Reads(late);
  EXPECT_EQ(reader.taken, 1);
  EXPECT_EQ(reader.twice, 1);
  const std::vector<ThreadMessage> rows = reader.RowsOf("group:g");
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows.front().content_type, ChatContentType::CryptoTx);
  EXPECT_EQ(rows.front().text, "Sent 0.5 ETH");
  EXPECT_EQ(rows.front().timestamp, then) << "its own time, not its arrival's";
  EXPECT_EQ(acted, 0) << "no family is even asked";
}

// The relay will not take it now: the row stays, nobody is told again, and the next message that reaches them brings it.
TEST_F(RelayRecordsTest, ALateCopyThatCannotGoNowGoesAfterTheNextMessageThatDoes) {
  KeepWhatIsMissed();
  const Peer near = Someone(1);
  const Peer far = Stranger(1);
  const std::string chat = GroupOf({&near, &far});
  const auto missed = mesh_->SendGroupMessage(chat, "missed");
  ASSERT_TRUE(missed);
  Settle(1);
  std::vector<DeliveryNotice> notices;
  mesh_->SetOnDeliveryNotice([&notices](const DeliveryNotice& notice) { notices.push_back(notice); });
  mesh_->SyncInboxFromWake(true); // the start is behind us
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  relay_->refuses = [&](const RelayEnvelope& record) { return record.message_id == missed->id; };
  (void)relay_->Take();
  Learn(far);
  Settle(1);
  constexpr size_t kTries = 1 + kMaxOutboxRetryAttempts;
  for (size_t tries = 2; tries <= kTries; ++tries) {
    mesh_->SyncInboxFromWake(true); // the outbox tries again
    Settle(tries);
  }
  mesh_->SyncInboxFromWake(true);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_->Asked(), kTries) << "tried as often as any, then no more";
  EXPECT_EQ(missed_.ListFor(far.account.account_id)->size(), 1u);
  EXPECT_TRUE(notices.empty());
  EXPECT_EQ(DeliveryOf(chat, missed->id), MessageDelivery::Relayed);

  relay_->refuses = nullptr;
  (void)relay_->Take();
  const auto next = mesh_->SendGroupMessage(chat, "next");
  ASSERT_TRUE(next);
  Settle(3);
  EXPECT_TRUE(missed_.ListFor(far.account.account_id)->empty());
  std::vector<std::string> to_far; // the other member's copy of the next one goes beside them, in no order with these
  for (const RelayEnvelope& record : relay_->Take()) {
    if (record.recipient_account_id == far.account.account_id) {
      to_far.push_back(record.message_id);
    }
  }
  EXPECT_EQ(to_far, (std::vector<std::string>{next->id, missed->id}));
}

// A message that waits to be tried again and is deleted on another device of ours goes no more; its chat goes on.
TEST_F(RelayRecordsTest, AMessageDeletedOnOurOtherDeviceIsNotSentAnyMore) {
  WeHave(2);
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  relay_->refuses = [](const RelayEnvelope&) { return true; };
  const auto deleted = mesh_->SendUserMessage(chat, "deleted");
  const auto next = mesh_->SendUserMessage(chat, "next");
  ASSERT_TRUE(deleted && next);
  Settle(1);
  ASSERT_TRUE(mesh_->SendStartedMs(deleted->id)) << "queued";
  DeleteOnOurOtherDevice(chat, deleted->id, {.peer_account = peer.account.account_id});
  EXPECT_FALSE(mesh_->SendStartedMs(deleted->id));
  relay_->refuses = nullptr;
  EXPECT_EQ(TakenInTheNextSyncs(),
            (std::set<std::pair<std::string, std::string>>{{next->id, peer.account.account_id}}));
}

// One a node relay took is delivered, and tried on at the relay that was down: no more once it is deleted there.
TEST_F(RelayRecordsTest, AMessageANodeRelayTookIsTriedNoMoreOnceOurOtherDeviceDeletedIt) {
  WeHave(2);
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  UseNodeRelayOf(peer.account.account_id);
  relay_->down = true;
  const auto deleted = mesh_->SendUserMessage(chat, "deleted");
  const auto kept = mesh_->SendUserMessage(chat, "kept");
  ASSERT_TRUE(deleted && kept);
  Settle(2);
  for (const std::string& id : {deleted->id, kept->id}) {
    EXPECT_FALSE(mesh_->SendStartedMs(id));
    EXPECT_EQ(DeliveryOf(chat, id), MessageDelivery::Relayed);
  }
  DeleteOnOurOtherDevice(chat, deleted->id, {.peer_account = peer.account.account_id});
  relay_->down = false;
  EXPECT_EQ(TakenInTheNextSyncs(),
            (std::set<std::pair<std::string, std::string>>{{kept->id, peer.account.account_id}}));
  EXPECT_EQ(node_relay_->Take().size(), 2u) << "one copy of each there";
}

// In a group: one member has it, the other's copy waits to be tried again.
TEST_F(RelayRecordsTest, AMembersCopyOfAMessageDeletedOnOurOtherDeviceIsNotSentAnyMore) {
  WeHave(2);
  const Peer near = Someone(1);
  const Peer far = Someone(1);
  const std::string chat = GroupOf({&near, &far});
  relay_->refuses = [&far](const RelayEnvelope& record) {
    return record.recipient_account_id == far.account.account_id;
  };
  const auto deleted = mesh_->SendGroupMessage(chat, "deleted");
  const auto kept = mesh_->SendGroupMessage(chat, "kept");
  ASSERT_TRUE(deleted && kept);
  Settle(4);
  ASSERT_TRUE(mesh_->SendStartedMs(deleted->id)) << "the far one's copy is queued";
  (void)relay_->Take(); // what the near one got
  DeleteOnOurOtherDevice(chat, deleted->id, {.group_id = "group:g"});
  EXPECT_FALSE(mesh_->SendStartedMs(deleted->id));
  relay_->refuses = nullptr;
  EXPECT_EQ(TakenInTheNextSyncs(), (std::set<std::pair<std::string, std::string>>{{kept->id, far.account.account_id}}));
}

// A late copy on its way ends with the message, and the member's other late ones go on.
TEST_F(RelayRecordsTest, ALateCopyOfAMessageDeletedOnOurOtherDeviceEndsAndHoldsNothingUp) {
  WeHave(2);
  KeepWhatIsMissed();
  const Peer near = Someone(1);
  const Peer far = Stranger(1);
  const std::string chat = GroupOf({&near, &far});
  auto deleted = mesh_->SendGroupMessage(chat, "one");
  auto missed = mesh_->SendGroupMessage(chat, "other");
  ASSERT_TRUE(deleted && missed);
  Settle(2);
  mesh_->SyncInboxFromWake(true); // the start is behind us
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  (void)relay_->Take();
  relay_->refuses = [](const RelayEnvelope&) { return true; };
  Learn(far);
  Settle(1); // the first goes alone, with our card, and is to be tried again
  if (!mesh_->SendStartedMs(deleted->id)) {
    std::swap(deleted, missed); // of one millisecond, either is the first
  }
  ASSERT_TRUE(mesh_->SendStartedMs(deleted->id));
  ASSERT_FALSE(mesh_->SendStartedMs(missed->id));
  DeleteOnOurOtherDevice(chat, deleted->id, {.group_id = "group:g"});
  relay_->refuses = nullptr;
  EXPECT_TRUE(TakenInTheNextSyncs().empty());

  const auto next = mesh_->SendGroupMessage(chat, "next"); // what reaches the member brings what they missed
  ASSERT_TRUE(next);
  const std::set<std::pair<std::string, std::string>> taken = TakenInTheNextSyncs();
  EXPECT_TRUE(taken.contains({next->id, far.account.account_id}));
  EXPECT_TRUE(taken.contains({missed->id, far.account.account_id}));
  EXPECT_FALSE(taken.contains({deleted->id, far.account.account_id}));
  EXPECT_TRUE(missed_.ListFor(far.account.account_id)->empty());
}

// A device that starts again: the rows of its last run.
TEST_F(RelayRecordsTest, TheStartSendsWhatWasMissedBeforeIt) {
  KeepWhatIsMissed();
  const Peer near = Someone(1);
  const Peer far = Stranger(1);
  const std::string chat = GroupOf({&near, &far});
  const auto missed = mesh_->SendGroupMessage(chat, "missed");
  ASSERT_TRUE(missed);
  Settle(1);
  watched_.Watch(nullptr, nullptr); // the card comes with nobody looking
  Learn(far);
  (void)relay_->Take();
  mesh_->KeepMissedCopies(&missed_);
  mesh_->SyncInboxFromWake(true);
  Settle(1);
  const std::vector<RelayEnvelope> late = relay_->Take();
  ASSERT_EQ(late.size(), 1u);
  EXPECT_EQ(late.front().message_id, missed->id);
  EXPECT_TRUE(missed_.ListFor(far.account.account_id)->empty());
}

// What a late copy is counted as, against what its records are: never less, and not much more.
TEST_F(RelayRecordsTest, ALateCopyIsCountedAsWhatItTakes) {
  KeepWhatIsMissed();
  for (const size_t ours : {size_t{1}, size_t{2}, size_t{kMaxAccountCardDevices}}) {
    WeHave(ours);
    for (const size_t theirs : {size_t{1}, size_t{2}, size_t{kMaxAccountCardDevices}}) {
      const Peer near = Someone(1);
      const Peer far = Stranger(theirs);
      const std::string chat = GroupOf({&near, &far});
      const std::vector<std::string> texts = {"short", std::string(20'000, 'b'), std::string(kMaxSentTextBytes, 'c')};
      for (const std::string& text : texts) {
        ASSERT_TRUE(mesh_->SendGroupMessage(chat, text));
      }
      Settle(texts.size());
      ASSERT_TRUE(roster_.RemoveMember("group:g", near.account.account_id));
      (void)relay_->Take();
      const std::vector<GroupMissedCopy> rows = *missed_.ListFor(far.account.account_id);
      ASSERT_EQ(rows.size(), texts.size());
      Learn(far);
      for (int n = 0; n < 10'000 && !missed_.ListFor(far.account.account_id)->empty(); ++n) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
      std::map<std::string, LateTakes> taken;
      for (const RelayEnvelope& record : relay_->Take()) {
        LateTakes& of = taken[record.message_id];
        of = of + LateTakes{.bytes = RelayRecordBytes(record), .records = 1};
      }
      for (const GroupMissedCopy& row : rows) {
        const LateTakes counted = mesh_->LateCopyTakes({.message = **store_.GetMessage(chat, row.message_id),
                                                        .member = {.member_identity = row.member_identity},
                                                        .with_card = row.message_id == rows.front().message_id});
        const std::string which = std::to_string(ours) + " of our devices, " + std::to_string(theirs) + " of theirs, " +
                                  std::to_string(taken[row.message_id].bytes) + " bytes";
        EXPECT_GE(counted.bytes, taken[row.message_id].bytes) << which;
        EXPECT_LE(counted.bytes, taken[row.message_id].bytes * 5 / 4) << which;
        EXPECT_EQ(counted.records, taken[row.message_id].records) << which;
      }
      ASSERT_TRUE(roster_.RemoveMember("group:g", far.account.account_id));
    }
  }
}

// Another account asks for our card: one record in ten minutes, however often it asks.
TEST_F(RelayRecordsTest, AnAccountThatAsksForOurCardGetsItOnceUntilOursIsNewer) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(1);
  mesh_->AnswerCardAsk("another device of ours", peer.account.account_id);
  for (int n = 0; n < 3; ++n) {
    mesh_->AnswerCardAsk(self, peer.account.account_id);
  }
  Settle(1);
  std::vector<RelayEnvelope> records = relay_->Take();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_TRUE(records.front().body.e2e.sender_card);

  WeHave(2); // a device linked: whoever asks now needs this card
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  Settle(1);
}

TEST_F(RelayRecordsTest, AnAnswerNoRelayTakesYetIsTheOneAnswer) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(1);
  std::mutex mu;
  std::set<std::string> tried;
  relay_->refuses = [&](const RelayEnvelope& record) {
    std::lock_guard lock(mu);
    tried.insert(record.message_id);
    return true;
  };
  for (int n = 0; n < 3; ++n) {
    mesh_->AnswerCardAsk(self, peer.account.account_id);
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  }
  std::lock_guard lock(mu);
  EXPECT_EQ(tried.size(), 1u);
}

// A device the peer linked after the answer: it is not sent the card for asking, but the next record it is in has it.
TEST_F(RelayRecordsTest, ADeviceLinkedAfterTheAnswerGetsOurCardWithTheNextMessage) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  Peer peer = Someone(1);
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  Settle(1);
  (void)relay_->Take();
  peer.devices.push_back(&test::NamedDevice("theirs-linked"));
  AccountCard card{.keys = peer.account.Card(), .nickname = "peer", .issued_at = 2000};
  for (const test::TestDevice* device : peer.devices) {
    card.devices.push_back(device->Entry());
  }
  ASSERT_TRUE(keys_.AddAccountCard(
      SignAccountCard(card, [&peer](const ByteVector& bytes) { return peer.account.Sign(bytes); }).value(),
      util::NowUnixMs(), "test"));
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "hello"));
  Settle(1); // the message alone
  const std::vector<RelayEnvelope> records = relay_->Take();
  EXPECT_TRUE(records.front().body.e2e.sender_card);
  ExpectEachDeviceReadsItOnce(peer, records, "hello");
}

// Many we have no tie with ask at once: a contact is answered all the same.
TEST_F(RelayRecordsTest, ThoseWeKnowAreAnsweredWhateverTheRestAsk) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer known = Someone(1);
  mesh_->SetTied([&known](const std::string& account) { return account == known.account.account_id; });
  for (size_t n = 0; n < kUntiedCardShowsPerWindow + 3; ++n) {
    mesh_->AnswerCardAsk(self, Someone(1).account.account_id);
  }
  mesh_->AnswerCardAsk(self, known.account.account_id);
  Settle(kUntiedCardShowsPerWindow + 1);
  EXPECT_EQ(relay_->Take().back().recipient_account_id, known.account.account_id);
}

// The app stopped and started again, more than once: the same ten minutes hold.
TEST_F(RelayRecordsTest, AnAccountSentOurCardByAnEarlierRunIsNotSentItAgain) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(1);
  const Peer other = Someone(1);
  const int64_t block = util::NowUnixMs() / kCardShowGapMs;
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  Settle(1);
  for (int run = 0; run < 2; ++run) {
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    mesh_.reset();
    StartMessaging();
    (void)relay_->Take();
    mesh_->AnswerCardAsk(self, peer.account.account_id);
    mesh_->AnswerCardAsk(self, run == 0 ? other.account.account_id : peer.account.account_id);
    ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
    if (util::NowUnixMs() / kCardShowGapMs != block) {
      GTEST_SKIP() << "the clock's ten minutes ended meanwhile";
    }
    Settle(run == 0 ? 1 : 0);
  }
}

TEST_F(RelayRecordsTest, WithNoMarkToReadThisRunsCountDecides) {
  class Unreadable final : public IControlLaneSeenStore {
  public:
    Roe<bool> FirstSight(const std::string&, const std::string&, int64_t) override { return Error("locked"); }
    void Forget(const std::string&, const std::string&) override {}
  } unreadable;
  WeHave(1);
  mesh_->SetControlLaneSeen(&unreadable);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(1);
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  mesh_->AnswerCardAsk(self, peer.account.account_id);
  Settle(1);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  mesh_->SetControlLaneSeen(&lane_seen_);
}

// A mark stands under the account beside its messages' ids: a message that names one as its id is no message.
TEST_F(RelayRecordsTest, AMessageWithAMarkForItsIdIsRefusedAsItIsRead) {
  WeHave(1);
  const Peer peer = Someone(1);
  mesh_->AnswerCardAsk(mesh_->OwnAccountCards().DevicePeerId().value(), peer.account.account_id);
  Settle(1);
  RelayEnvelope envelope = relay_->Take().front();
  EXPECT_TRUE(ParseRelayEnvelope(RelayEnvelopeToJson(envelope)));
  envelope.message_id = CardShownMark(1, 1);
  EXPECT_FALSE(ParseRelayEnvelope(RelayEnvelopeToJson(envelope)));
}

// A device asks for its copy of a message of ours: one record, however often it asks, and in later runs too.
TEST_F(RelayRecordsTest, ADeviceThatAsksForItsCopyGetsItOnce) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(2);
  const Peer other = Someone(1);
  const auto direct = mesh_->SendUserMessage(ChatWith(peer), "direct");
  ASSERT_TRUE(direct);
  Settle(1);
  const auto group = mesh_->SendGroupMessage(GroupOf({&peer, &other}), "group");
  ASSERT_TRUE(group);
  Settle(3);
  (void)relay_->Take();
  const auto ask = [&](const Peer& asker, const size_t device, const std::string& message_id,
                       const std::string& group_id) {
    mesh_->AnswerCopyAsk({.message_id = message_id,
                          .group_id = group_id,
                          .to_device = self,
                          .from_device = asker.devices[device]->peer_id},
                         asker.account.account_id);
  };
  for (int n = 0; n < 3; ++n) {
    ask(peer, 0, direct->id, "");
    ask(peer, 0, group->id, "group:g");
  }
  Settle(2);
  const std::vector<RelayEnvelope> copies = relay_->Take();
  Reader reader(peer.account, *peer.devices[0], mesh_->OwnAccountCards().Card(util::NowUnixMs()).value());
  reader.BelongsTo("group:g", identity_.Get()->account_id);
  reader.Reads(copies);
  EXPECT_EQ(reader.taken, 2);

  ask(peer, 1, group->id, "group:g"); // the account's other device
  ask(other, 0, group->id, "group:g");
  Settle(2);
  (void)relay_->Take();

  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  mesh_.reset();
  StartMessaging();
  ask(peer, 0, direct->id, "");
  ask(peer, 1, group->id, "group:g");
  ask(peer, 1, direct->id, ""); // not asked for before
  Settle(1);
  const std::vector<RelayEnvelope> later = relay_->Take();
  ASSERT_EQ(later.size(), 1u);
  EXPECT_EQ(later.front().message_id, direct->id);
}

// Long messages, in a chat of two and in a group: a day's part is counted in what the copies take on the relay.
TEST_F(RelayRecordsTest, CopiesAskedForEndWithADaysPartOfBytes) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  const std::string group = GroupOf({&peer});
  std::vector<CopyAsk> asks;
  for (size_t n = 0; n < 36; ++n) {
    const auto direct = mesh_->SendUserMessage(chat, std::string(kMaxSentTextBytes, 'a'));
    const auto in_group = mesh_->SendGroupMessage(group, std::string(kMaxSentTextBytes, 'b'));
    ASSERT_TRUE(direct && in_group);
    asks.push_back({.message_id = direct->id, .to_device = self, .from_device = peer.devices[0]->peer_id});
    asks.push_back({.message_id = in_group->id,
                    .group_id = "group:g",
                    .to_device = self,
                    .from_device = peer.devices[0]->peer_id});
  }
  Settle(asks.size());
  (void)relay_->Take();
  for (const CopyAsk& ask : asks) {
    mesh_->AnswerCopyAsk(ask, peer.account.account_id);
  }
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  const std::vector<RelayEnvelope> copies = relay_->Take();
  size_t bytes = 0;
  for (const RelayEnvelope& copy : copies) {
    bytes += RelayRecordBytes(copy);
  }
  EXPECT_LT(copies.size(), asks.size());
  EXPECT_GE(bytes, kCopyAnswerBytesPerDay);
  EXPECT_LT(bytes, kCopyAnswerBytesPerDay + kMaxRelayRecordBytes);
}

// After a restart a device asks again for all it was sent: that uses up nothing of what it may still be sent.
TEST_F(RelayRecordsTest, AskingAgainForWhatAnEarlierRunSentLeavesTheDaysPart) {
  WeHave(1);
  const std::string self = mesh_->OwnAccountCards().DevicePeerId().value();
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  std::vector<std::string> ids;
  for (size_t n = 0; n < kCopyAnswersPerDay + 1; ++n) {
    ids.push_back(mesh_->SendUserMessage(chat, "text")->id);
  }
  Settle(ids.size());
  (void)relay_->Take();
  // What the earlier run left: a mark for each but the last.
  const std::string device = peer.devices[0]->peer_id;
  for (size_t n = 0; n + 1 < ids.size(); ++n) {
    ASSERT_TRUE(*lane_seen_.FirstSight(peer.account.account_id, CopySentMark(ids[n], device), util::NowUnixMs()));
  }
  for (const std::string& id : ids) {
    mesh_->AnswerCopyAsk({.message_id = id, .to_device = self, .from_device = device}, peer.account.account_id);
  }
  Settle(1);
  const std::vector<RelayEnvelope> copies = relay_->Take();
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(copies.front().message_id, ids.back());
}

/** A message of about `bytes` that a device stores as it comes. */
SendRelayOptions Large(const size_t bytes) {
  SendRelayOptions options;
  options.content_type = ChatContentType::CryptoTx;
  options.payload_json =
      R"({"chain_id":"1","asset":"ETH","amount":"0.5","direction":"out","tx_hash":"0xabc","status":")" +
      std::string(bytes, 'x') + R"(","to_address":"0xdef"})";
  return options;
}

// A message with no room for our card beside it: the card goes ahead of it, and each device reads it, one that had not
// our card too.
TEST_F(RelayRecordsTest, AMessageWithNoRoomForOurCardHasItAhead) {
  WeHave(kMaxAccountCardDevices); // the largest card
  for (const size_t theirs : {size_t{1}, size_t{2}, size_t{kMaxAccountCardDevices}}) {
    const Peer peer = Someone(theirs);
    const auto sent = mesh_->SendUserMessage(ChatWith(peer), "line", Large(82'136));
    ASSERT_TRUE(sent) << sent.error().message;
    Settle(1 + theirs); // the notice once, then a record for each device
    const std::vector<RelayEnvelope> records = relay_->Take();
    ASSERT_EQ(records.size(), 1 + theirs);
    EXPECT_EQ(DeliveryOf(ChatWith(peer), sent->id), MessageDelivery::Relayed);
    EXPECT_TRUE(records.front().body.e2e.sender_card);
    EXPECT_EQ(records.front().route.kind, kRelayRouteControl);
    EXPECT_EQ(records.front().relay_ttl_s, 0) << "kept as long as a message";
    EXPECT_FALSE(records.front().relay_wake_urgent);
    EXPECT_TRUE(records.front().relay_wake_hint.empty());
    for (size_t n = 1; n < records.size(); ++n) {
      EXPECT_FALSE(records[n].body.e2e.sender_card);
      EXPECT_LE(RelayRecordBytes(records[n]), kMaxRelayRecordBytes);
    }
    for (const test::TestDevice* device : peer.devices) {
      Reader reader(peer.account, *device, std::nullopt);
      reader.Reads(records);
      EXPECT_EQ(reader.taken, 1);
      EXPECT_EQ(reader.Texts(), (std::vector<std::string>{"line"})) << "and nothing of the notice";
      ASSERT_TRUE(reader.SendersCard());
      EXPECT_EQ(reader.SendersCard()->devices.size(), size_t{kMaxAccountCardDevices});
    }
  }
}

TEST_F(RelayRecordsTest, MessagesThatFollowEachOtherHaveOneCardAhead) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(1);
  const Peer other = Someone(1);
  for (int n = 0; n < 3; ++n) {
    ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "line", Large(82'136)));
  }
  Settle(1 + 3);
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(other), "line", Large(82'136)));
  Settle(1 + 3 + 2);
  const std::vector<RelayEnvelope> records = relay_->Take();
  ASSERT_EQ(records.size(), 6u);
  Reader reader(peer.account, *peer.devices[0], std::nullopt);
  reader.Reads({records.begin(), records.begin() + 4});
  EXPECT_EQ(reader.taken, 3);
}

// Our card changed: the messages after that have the new one ahead of them.
TEST_F(RelayRecordsTest, ANewerCardOfOursGoesAheadAnew) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(1);
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "line", Large(82'136)));
  Settle(2);
  (void)relay_->Take();
  AccountCard card = mesh_->OwnAccountCards().Card(util::NowUnixMs()).value();
  const int64_t now = card.issued_at += 1;
  ASSERT_TRUE(mesh_->OwnAccountCards().Learn(
      SignAccountCard(card, [this](const auto& bytes) { return identity_.SignAccountBytes(bytes); }).value(),
      util::NowUnixMs()));
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "line", Large(82'136)));
  Settle(2);
  Reader reader(peer.account, *peer.devices[0], std::nullopt);
  reader.Reads(relay_->Take());
  EXPECT_EQ(reader.taken, 1);
  ASSERT_TRUE(reader.SendersCard());
  EXPECT_EQ(reader.SendersCard()->issued_at, now);
}

TEST_F(RelayRecordsTest, OneThatHasRoomForOurCardGoesAsBefore) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(1);
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "line", Large(55'000)));
  Settle(1);
  EXPECT_TRUE(relay_->Take().front().body.e2e.sender_card);
}

// Stopped before it was out: the next run makes the two anew.
TEST_F(RelayRecordsTest, AfterAStartAMessageStillQueuedHasOurCardAheadAgain) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  size_t asked = 0;
  relay_->refuses = [&asked](const RelayEnvelope& record) {
    return ++asked > 0 && record.route.kind != kRelayRouteControl;
  };
  const auto sent = mesh_->SendUserMessage(chat, "line", Large(82'136));
  ASSERT_TRUE(sent);
  Settle(2); // the notice is there, the message is not
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Pending);
  mesh_->SyncInboxFromWake(true); // a try in the same run: the message alone
  Settle(3);
  (void)relay_->Take();
  mesh_.reset();
  relay_->refuses = nullptr;
  StartMessaging();
  ASSERT_TRUE(mesh_->ResendStoredMessage(chat, sent->id));
  Settle(2);
  const std::vector<RelayEnvelope> records = relay_->Take();
  Reader reader(peer.account, *peer.devices[0], std::nullopt);
  reader.Reads(records);
  EXPECT_EQ(reader.taken, 1);
}

// A mailbox with room for the card and not for the message: the card is left there once, the message has its tries.
TEST_F(RelayRecordsTest, AMessageAMailboxHasNoRoomForLeavesTheCardOnce) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(1);
  const std::string chat = ChatWith(peer);
  relay_->refuses = [](const RelayEnvelope& record) { return record.route.kind != kRelayRouteControl; };
  const auto sent = mesh_->SendUserMessage(chat, "line", Large(82'136));
  ASSERT_TRUE(sent);
  size_t asked = 2;
  Settle(asked);
  for (int again = 0; again < kMaxOutboxRetryAttempts; ++again) {
    EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Pending);
    mesh_->SyncInboxFromWake(true);
    Settle(++asked);
  }
  EXPECT_EQ(DeliveryOf(chat, sent->id), MessageDelivery::Failed);
  EXPECT_EQ(relay_->Take().size(), 1u) << "the card";
  mesh_->SyncInboxFromWake(true);
  Settle(0);
}

// A full group's statement, signed, in the answer to a member's device that has none of our cards.
TEST_F(RelayRecordsTest, ARosterAnswerWithALargeStatementReachesADeviceWithoutOurCard) {
  WeHave(kMaxAccountCardDevices);
  test::Person& owner = test::Named("owner");
  GroupRosterStatement draft{.roster_epoch = 12};
  draft.members.push_back(test::Row(owner.Id(), MemberRole::Owner));
  const auto account = [](const size_t n) { return "account:" + std::string(39, 'k') + std::to_string(1000 + n); };
  for (size_t n = 1; n < 50; ++n) {
    draft.members.push_back(test::Row(account(n), MemberRole::Member, owner.Id()));
  }
  for (size_t n = 0; n < 100; ++n) {
    draft.links.push_back({.link_id = std::string(28, 'b') + std::to_string(1000 + n),
                           .secret_hash = std::string(64, 'c'),
                           .maker = account(1 + (n % 49)),
                           .expires_at = test::kNowMs,
                           .max_uses = 50});
  }
  const std::string one = group_roster_sync_codec::EncodeStatement(test::SignedStatement(owner, draft));
  for (size_t n = 0; one.size() + (n * 205) < 82'000; ++n) {
    draft.removed.push_back({.identity = account(2000 + n),
                             .removal = std::string(60, 'd') + std::to_string(1000 + n),
                             .removed_by = owner.Id()});
  }
  group_roster_sync_codec::RosterReply reply{.group_id = test::kGroupId, .request_id = "r1"};
  reply.statement = test::SignedStatement(owner, draft);
  const std::string detail = group_roster_sync_codec::EncodeReply(reply);
  EXPECT_GT(detail.size(), 80'000u);
  const auto control =
      GroupMembershipCodec::BuildSystemMessage(std::string(), GroupMembershipControlType::GroupRosterReply,
                                               "Group members", detail, identity_.Get()->account_id);
  ASSERT_TRUE(control);
  const Peer peer = Someone(2);
  ASSERT_TRUE(mesh_->SendControl(peer.account.account_id, *control, false, true));
  Settle(3);
  const std::vector<RelayEnvelope> records = relay_->Take();
  for (const RelayEnvelope& record : records) {
    EXPECT_LE(RelayRecordBytes(record), kMaxRelayRecordBytes);
  }
  for (const test::TestDevice* device : peer.devices) {
    std::string came;
    SystemControlRegistry controls;
    SystemControlFamily family;
    family.name = "roster";
    family.owns = [](const ThreadMessage& message) {
      return message.payload_json.find("group_roster_reply") != std::string::npos;
    };
    family.on_lane = family.owns;
    family.apply = [&came](ThreadMessage& message, const SystemControlContext&) -> Roe<void> {
      came = ParseObject(message.payload_json).value().getString("detail").value_or("");
      return {};
    };
    controls.Bind(std::move(family));
    Reader reader(peer.account, *device, std::nullopt);
    reader.SetSystemControls(controls);
    reader.Reads(records);
    const auto read = group_roster_sync_codec::DecodeReply(came);
    ASSERT_TRUE(read) << came.size();
    ASSERT_TRUE(read->statement);
    EXPECT_TRUE(group_roster_statement::Verify(*read->statement, owner.Id()));
    EXPECT_EQ(read->statement->removed.size(), draft.removed.size());
  }
}

// The relay lost the card that went ahead of a statement and kept the statement: the device asks for the card, the
// group's next message shows it is behind, and it gets the statement by asking for the members.
TEST_F(RelayRecordsTest, AStatementWhoseCardAheadIsLostComesByTheNextGroupMessage) {
  WeHave(kMaxAccountCardDevices);
  const Peer peer = Someone(1);
  const std::string group = "group:g";
  (void)GroupOf({&peer});
  GroupInviteGate gate([](const std::string&) { return GroupInviteGate::InviterStanding::Contact; }, roster_);
  HubGroupMembershipMessaging messaging(*mesh_);
  GroupMembershipWorkflow groups(store_, contacts_, identity_, roster_, gate, messaging, keys_);
  const LocalIdentity me = identity_.Get().value();
  GroupRosterStatement draft{.group_id = group, .roster_epoch = 12, .title = "g"};
  draft.members.push_back({.identity = me.account_id, .role = MemberRole::Owner});
  draft.members.push_back({.identity = peer.account.account_id, .role = MemberRole::Member});
  for (size_t n = 0; n < 380; ++n) {
    draft.removed.push_back({.identity = "account:" + std::string(39, 'r') + std::to_string(1000 + n),
                             .removal = std::string(60, 'd') + std::to_string(1000 + n),
                             .removed_by = me.account_id});
  }
  const auto statement =
      group_roster_statement::SignStatement(identity_, me.account_signing_public_key_b64, std::move(draft));
  ASSERT_TRUE(statement) << statement.error().message;
  ASSERT_TRUE(group_roster_sync::KeepAndCatchUp(roster_, *statement, {}, util::NowUnixMs()));
  const std::string detail = group_roster_sync_codec::EncodeStatement(*statement);
  ASSERT_GT(detail.size(), 70'000u);

  SendRelayOptions stated;
  stated.content_type = ChatContentType::System;
  stated.payload_json =
      GroupMembershipCodec::BuildSystemMessage(std::string(), GroupMembershipControlType::GroupRosterStatement,
                                               "Group members updated", detail, me.account_id)
          ->payload_json;
  ASSERT_TRUE(mesh_->SendUserMessage(ChatWith(peer), "Group members updated", stated));
  Settle(2);
  std::vector<RelayEnvelope> records = relay_->Take();
  ASSERT_EQ(records.size(), 2u);
  records.erase(records.begin()); // the card
  Reader reader(peer.account, *peer.devices[0], std::nullopt);
  reader.BelongsTo(group, me.account_id);
  reader.Reads(records);
  EXPECT_EQ(reader.taken, 0);
  ASSERT_EQ(reader.cards_asked_of, std::vector<std::string>{me.peer_id});

  mesh_->AnswerCardAsk(reader.cards_asked_of.front(), peer.account.account_id);
  Settle(1);
  reader.Reads(relay_->Take());
  ASSERT_TRUE(reader.SendersCard());
  EXPECT_EQ(reader.StatementOf(group), 0u) << "the card brings nothing of the statement";

  ASSERT_TRUE(mesh_->SendGroupMessage((*store_.FindGroupThread(group))->id, "hello"));
  Settle(1);
  reader.Reads(relay_->Take());
  EXPECT_EQ(reader.taken, 1);
  ASSERT_EQ(reader.behind_in, group);

  ASSERT_TRUE(groups.AnswerRosterRequest(reader.AsksForTheRosterOf(group), peer.account.account_id));
  Settle(1); // the relay took our card an hour ago at most: it is not left there again
  records = relay_->Take();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_FALSE(records.front().body.e2e.sender_card);
  EXPECT_LE(RelayRecordBytes(records.front()), kMaxRelayRecordBytes);
  reader.Reads(records);
  EXPECT_GE(reader.StatementOf(group), 12u);
  EXPECT_EQ(DeliveryOf(ChatWith(peer), store_.GetMessages(ChatWith(peer))->back().id), MessageDelivery::Relayed);
}

} // namespace
} // namespace pp::messaging
