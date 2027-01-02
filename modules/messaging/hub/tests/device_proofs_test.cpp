// Which of an account's devices proved themselves, kept with its card: what a device signed as the account's proves it,
// whichever way it came — the control lane, a chat, a group — and also when the account is Blocked and the message is
// dropped. Through a whole hub, from the network's inbound port to the kept cards.
#include "messaging/hub/ConversationsHub.h"
#include "messaging/hub/HubNetworkOwner.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "delivery/testing/FakePeerReach.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/CryptoConstants.h"
#include "core/directory/DirectoryCodecs.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "messaging/testing/TestAccount.h"
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kCardAt = 1'000;
constexpr int64_t kLater = 2'000;

/** No network, but for its inbound port and what its reach is told: the test hands the hub a peer's envelope as a link
 *  would. */
class HandingNetwork final : public RecordsNetwork {
public:
  HandingNetwork(Ports& ports, delivery::FakePeerReach& reach) : ports_(ports), reach_(reach) {}
  void SetPorts(Ports ports) override { ports_ = std::move(ports); }
  void SetProfileDataDir(std::string dir) override { none_->SetProfileDataDir(std::move(dir)); }
  void SetContent(std::shared_ptr<CasStore> content) override { none_->SetContent(std::move(content)); }
  bool Attach(WorkerPost post) override { return none_->Attach(std::move(post)); }
  void Detach() override { none_->Detach(); }
  bool Attached() const override { return none_->Attached(); }
  std::shared_ptr<IDirectMessageClient> DirectChat() const override { return none_->DirectChat(); }
  std::shared_ptr<IAccountCardExchange> AccountCards() const override { return none_->AccountCards(); }
  std::shared_ptr<IChatHistoryPeerClient> History() const override { return none_->History(); }
  std::shared_ptr<IChatBlobPeerClient> BlobClient() const override { return none_->BlobClient(); }
  std::shared_ptr<IChatBlobPeerService> BlobService() const override { return none_->BlobService(); }
  std::shared_ptr<delivery::IRelayLinks> RelayLinks() override { return none_->RelayLinks(); }
  IPeerReach& Reach() override { return reach_; }
  const IPeerReach& Reach() const override { return reach_; }
  delivery::Audience CardAudience() const override { return none_->CardAudience(); }
  void RegisterEndpoint(const std::string& key, const std::string& at) override { none_->RegisterEndpoint(key, at); }
  void RegisterEndpoints(const std::string& key, const std::vector<std::string>& at) override {
    none_->RegisterEndpoints(key, at);
  }
  void SecondPassed() override { none_->SecondPassed(); }
  void ReachDevice(const std::string& peer_id, std::function<void(bool)> done) override {
    none_->ReachDevice(peer_id, std::move(done));
  }

private:
  Ports& ports_;
  delivery::FakePeerReach& reach_;
  std::unique_ptr<RecordsNetwork> none_ = NoRecordsNetwork();
};

class HandingOwner final : public HubNetworkOwner {
public:
  std::unique_ptr<RecordsNetwork> BuildRecordsNetwork(RecordsNetwork::Stores) override {
    return std::make_unique<HandingNetwork>(ports, reach);
  }
  bool Running() override { return false; }
  std::vector<std::string> PublishedAddresses() override { return {}; }
  bool AutomaticDownloadsWait() const override { return false; }

  RecordsNetwork::Ports ports;
  delivery::FakePeerReach reach;
};

/** The ways a peer's message comes. */
struct Route {
  std::string kind;
  std::string name;
};
void PrintTo(const Route& route, std::ostream* os) {
  *os << route.name;
}

class DeviceProofsTest : public ::testing::TestWithParam<Route> {
protected:
  void SetUp() override {
    AppRuntime::Initialize(AppRuntimeConfig{});
    auto opened = ProfileData::Open(
        {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex},
        dir_.string(), "");
    ASSERT_TRUE(opened);
    profile_ = std::move(*opened);
    ASSERT_TRUE(profile_->identity->SetDek(ByteVector(kDataEncryptionKeySize, 7)));
    auto us = profile_->identity->LoadOrCreate();
    ASSERT_TRUE(us);
    runtimes_.OpenProfile(*profile_);
    hub_->SetMeshOwner(&network_);
    hub_->SetOnKeptCardChanged([this](const std::string& account) {
      told_ += account == bo_.account_id ? 1 : 0; // our own card, first made for an answer, is told too
    });
    ASSERT_TRUE(hub_->Initialize(HubSettings{}, *profile_));

    Contact contact;
    contact.id = "bo";
    contact.display_name = "Bo";
    contact.ids.push_back({.kind = core::ContactIdKind::Account, .value = bo_.account_id});
    ASSERT_TRUE(profile_->contacts->Upsert(contact));
    // A group we share: a group's copy is read from its members only.
    GroupMetadata group;
    group.group_id = "g1";
    group.owner_identity = us->account_id;
    ASSERT_TRUE(profile_->rosters->UpsertMetadata(group));
    ASSERT_TRUE(profile_->threads->FindOrCreateGroupThread("g1", "Hikers", {}));
    for (const std::string& member : {us->account_id, bo_.account_id}) {
      ASSERT_TRUE(profile_->rosters->UpsertMember("g1", {.member_identity = member}));
    }
    ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bo_.DeviceCard(kCardAt), util::NowUnixMs(), "directory"));
    (void)Told();
  }
  void TearDown() override {
    hub_.Free(); // as the app: what is under way ends, then the hub closes
    runtimes_.CloseProfile();
    profile_.reset();
    AppRuntime::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  void Block() { ASSERT_TRUE(profile_->contacts->BlockAccountIfPresent(bo_.account_id)); }
  /** Bo's message by this route, signed at `at` by `device`. What it says cannot be read: only who signed it counts. */
  RelayEnvelope SignedBy(const test::TestDevice& device, const int64_t at,
                         const std::optional<int64_t> card_at = std::nullopt) const {
    RelayEnvelope envelope;
    envelope.message_id = util::GenerateUuid();
    envelope.sender_contact_id = bo_.account_id;
    envelope.sender_device = device.peer_id;
    envelope.route.kind = GetParam().kind;
    envelope.route.channel = ThreadChannel::E2ePublic;
    envelope.timestamp = at;
    envelope.body.e2e.copies = {RelayCopy{
        .session_epoch = 1,
        .sender_seq = GetParam().kind == kRelayRouteControl ? 0u : 1u,
        .payload_b64 = Base64Encode(WriteTypedBlob(pp::crypto::BlobKind::kAeadSealed, ByteVector(48, 0x5a)).value())}};
    envelope.body.e2e.sender_card_at = card_at; // signed too, when it says one
    EXPECT_TRUE(EnvelopeSigner::Sign(envelope, [&](const std::vector<uint8_t>& bytes) { return device.Sign(bytes); }));
    return envelope;
  }
  void Hand(const RelayEnvelope& envelope) {
    ASSERT_TRUE(network_.ports.inbound);
    network_.ports.inbound(envelope, bo_.device.peer_id);
  }
  std::vector<std::string> Proven() const {
    auto kept = profile_->peer_cards->Get(bo_.account_id);
    return kept && *kept ? (*kept)->proven_devices : std::vector<std::string>{};
  }
  size_t Threads() const { return profile_->threads->ListThreads().value().size(); }
  /** How often the app was told of Bo's card since the last call, once the workers are done. */
  int Told() {
    EXPECT_TRUE(AppRuntime::DrainWorkersThenUI());
    return told_.exchange(0);
  }

  using Names = std::vector<std::string>;
  const test::TestAccount bo_ = test::TestAccount::Make();
  std::filesystem::path dir_ = std::filesystem::temp_directory_path() / ("pp_device_proofs_" + util::GenerateUuid());
  std::atomic<int> told_{0};
  HandingOwner network_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
};

TEST_P(DeviceProofsTest, AMessageItsDeviceSignedProvesTheDevice) {
  EXPECT_EQ(Proven(), Names{}) << "a card alone proves none of its devices";
  Hand(SignedBy(bo_.device, kLater));
  EXPECT_EQ(Proven(), Names{bo_.device.peer_id});
  EXPECT_EQ(Told(), 1);
  Hand(SignedBy(bo_.device, kLater + 1));
  EXPECT_EQ(Told(), 0) << "proven already: nothing changed";
}

// A contact's addresses are booked for its proven devices, so the network is told of the contact again at the proof.
TEST_P(DeviceProofsTest, ANewlyProvenDeviceHasItsContactNotedAgain) {
  ASSERT_TRUE(network_.ports.proven_devices_of);
  EXPECT_EQ(network_.ports.proven_devices_of(bo_.account_id), Names{});
  const size_t before = network_.reach.ContactsNoted().size();
  const auto noted = [this, before] {
    EXPECT_TRUE(AppRuntime::DrainWorkersThenUI());
    const Names all = network_.reach.ContactsNoted();
    return Names(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
  };
  Hand(SignedBy(bo_.device, kCardAt - 1));
  EXPECT_EQ(noted(), Names{}) << "it proved nothing";
  Hand(SignedBy(bo_.device, kLater));
  EXPECT_EQ(noted(), Names{"bo"});
  EXPECT_EQ(network_.ports.proven_devices_of(bo_.account_id), Names{bo_.device.peer_id});
  Hand(SignedBy(bo_.device, kLater + 1));
  EXPECT_EQ(noted(), Names{"bo"}) << "proven already: not again";
}

TEST_P(DeviceProofsTest, ABlockedAccountsDroppedMessageProvesItsDeviceAndDoesNothingElse) {
  Block();
  (void)Told();
  const size_t before = Threads();
  Hand(SignedBy(bo_.device, kLater));
  EXPECT_EQ(Proven(), Names{bo_.device.peer_id});
  EXPECT_EQ(Told(), 1);
  EXPECT_EQ(Threads(), before) << "dropped";
}

TEST_P(DeviceProofsTest, AMessageItsDeviceDidNotSignProvesNothing) {
  RelayEnvelope other_key = SignedBy(test::NamedDevice("not Bo's"), kLater);
  other_key.sender_device = bo_.device.peer_id;
  RelayEnvelope changed = SignedBy(bo_.device, kLater);
  changed.timestamp = kLater + 1;
  for (const bool blocked : {false, true}) {
    SCOPED_TRACE(blocked ? "Blocked" : "a contact");
    if (blocked) {
      Block();
    }
    Hand(other_key);
    Hand(changed);
    Hand(SignedBy(test::NamedDevice("not on Bo's card"), kLater));
    EXPECT_EQ(Proven(), Names{});
  }
}

TEST_P(DeviceProofsTest, AMessageSignedBeforeTheKeptCardProvesNothing) {
  for (const bool blocked : {false, true}) {
    SCOPED_TRACE(blocked ? "Blocked" : "a contact");
    if (blocked) {
      Block();
    }
    Hand(SignedBy(bo_.device, kCardAt - 1));
    EXPECT_EQ(Proven(), Names{});
  }
  Hand(SignedBy(bo_.device, kCardAt));
  EXPECT_EQ(Proven(), Names{bo_.device.peer_id}) << "at the card's own time it does";
}

// A message that names the card its device signed it under is judged by that, whatever either clock says.
TEST_P(DeviceProofsTest, AMessageProvesItsDeviceUnderTheCardItNames) {
  for (const bool blocked : {false, true}) {
    SCOPED_TRACE(blocked ? "Blocked" : "a contact");
    if (blocked) {
      Block();
    }
    Hand(SignedBy(bo_.device, kLater, kCardAt - 1));
    EXPECT_EQ(Proven(), Names{}) << "an older card, by a clock that is ahead";
    Hand(SignedBy(bo_.device, kLater, kCardAt + 1));
    EXPECT_EQ(Proven(), Names{}) << "a card not kept here";
  }
  Hand(SignedBy(bo_.device, kCardAt - 1, kCardAt));
  EXPECT_EQ(Proven(), Names{bo_.device.peer_id}) << "the kept card, by a clock that is behind";
}

// What a history answer names is the card of ours kept here, and asking for it issues none, also when one is due.
TEST_P(DeviceProofsTest, TheCardAnAnswerNamesIsTheOneKept) {
  ASSERT_TRUE(network_.ports.own_card_at);
  const std::string us = profile_->identity->Get()->account_id;
  const auto kept = [&]() -> int64_t {
    const auto record = profile_->peer_cards->Get(us);
    return record && *record && (*record)->newest_card ? (*record)->newest_card->issued_at : 0;
  };
  OwnCards& own = hub_->MeshMessaging().OwnAccountCards();
  const int64_t first = own.Card(util::NowUnixMs()).value().issued_at;
  (void)Told(); // our other devices are told of it on a worker, which sends our card: done before the next one is due
  EXPECT_EQ(network_.ports.own_card_at(), first);
  ASSERT_TRUE(profile_->identity->Modify([](LocalIdentity& identity) {
    identity.nickname = "renamed"; // the next card we send says so
    return true;
  }));
  EXPECT_EQ(network_.ports.own_card_at(), first);
  EXPECT_EQ(kept(), first);
  const int64_t next = own.Card(util::NowUnixMs()).value().issued_at;
  ASSERT_GT(next, first);
  EXPECT_EQ(network_.ports.own_card_at(), next);
}

TEST_P(DeviceProofsTest, ACardTheMessageBringsIsKeptBeforeItsDeviceIsProvenAndNeverABlockedAccounts) {
  const test::TestDevice linked = test::NamedDevice("Bo's second");
  AccountCard newer = bo_.DeviceCard(kLater);
  newer.devices.push_back(linked.Entry());
  newer = SignAccountCard(newer, [this](const ByteVector& bytes) { return bo_.Sign(bytes); }).value();
  RelayEnvelope envelope = SignedBy(linked, kLater);
  envelope.body.e2e.sender_card = AccountCardToJson(newer);

  Block();
  Hand(envelope);
  EXPECT_EQ(Proven(), Names{});
  EXPECT_EQ(profile_->peer_cards->Get(bo_.account_id).value()->issued_at, kCardAt) << "the carried card is not kept";

  auto contact = profile_->contacts->Get("bo");
  ASSERT_TRUE(contact && *contact);
  (*contact)->local.trust = TrustLevel::Friendly;
  ASSERT_TRUE(profile_->contacts->Upsert(**contact));
  Hand(envelope);
  EXPECT_EQ(profile_->peer_cards->Get(bo_.account_id).value()->issued_at, kLater);
  EXPECT_EQ(Proven(), Names{linked.peer_id});
}

INSTANTIATE_TEST_SUITE_P(Routes, DeviceProofsTest,
                         ::testing::Values(Route{kRelayRouteControl, "Lane"}, Route{kRelayRouteDirect, "Direct"},
                                           Route{kRelayRouteGroup, "Group"}),
                         [](const ::testing::TestParamInfo<Route>& info) { return info.param.name; });

} // namespace
} // namespace pp::messaging
