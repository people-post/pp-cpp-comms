// What a page asks of our node relays, on a whole hub: with no profile open every change and every read says the list is
// closed and the lists are empty; paying the owner of a relay we are invited to writes the line it says into the chat
// with them in the same call: the owner's end notice from its offers, the card from a quote, "seen" and the paid time
// from a status; a refusal and an answer that revoked us write none. The relay answers from memory, no mesh.
#include "messaging/hub/ConversationsHub.h"
#include "delivery/hub/OwnerKey.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/runtime/AppRuntime.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/CryptoUtil.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/net/RelayPayment.h"
#include "core/net/certificate/NodeRelayRecords.h"
#include "core/payment/codec/PayReference.h"
#include "delivery/IRelayLinks.h"
#include "delivery/RelayPayLines.h"
#include "delivery/hub/NodeRelaysWorkflow.h"
#include "delivery/types/NodeRelayLines.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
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

constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;
constexpr uint64_t kPrice = 2'500'000;
const RelayPayTo kPayTo{.network_id = "pp-testnet", .account = 1042};

RelayId RelayOf(const uint8_t fill) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value();
}

/** A friend's node relay: its owner's offers and end notice, and the quote it gives us. */
class FriendsRelay final : public IRelayLink {
public:
  Roe<RelayAnswer> Call(const std::string_view op, const Object& /*body*/) override {
    if (op == "owner-members") {
      ++members_read;
      return RelayAnswer{.status = 200, .body = R"({"members":[]})"};
    }
    if (op == "offers") {
      return RelayAnswer{.status = 200, .body = DumpJson(RelayOffersAnswerToJson(offers))};
    }
    if (op == "pay-quote") {
      if (refused) {
        return RelayAnswer{.status = 503, .body = R"({"error":"x","code":"payment_unavailable"})"};
      }
      Object json = RelayPayQuoteToJson(quote);
      SetRelayMembership(json, membership);
      return RelayAnswer{.status = 200, .body = DumpJson(json)};
    }
    return Error("no such op");
  }
  void Detach() override {}

  RelayOffersAnswer offers;
  RelayPayQuote quote;
  RelayMembership membership = RelayMembership::kUnstated;
  bool refused = false;
  std::atomic<int> members_read{0};
};

/** The network's way to node relays: the friend's, whatever PeerId is asked for. */
class OneRelay final : public IRelayLinks {
public:
  explicit OneRelay(std::shared_ptr<FriendsRelay> relay) : relay_(std::move(relay)) {}
  std::shared_ptr<IRelayLink> Link(const std::string&, std::vector<std::string>) override { return relay_; }
  std::shared_ptr<IStoreChannelOpener> StoreOpener(const std::string&, std::vector<std::string>) override {
    return nullptr;
  }
  std::shared_ptr<IRelayWatch> Watch(RelayWatchOptions) override { return nullptr; }
  void NameRelays(const std::string&, const std::vector<std::string>&) override {}

private:
  std::shared_ptr<FriendsRelay> relay_;
};

class NodeRelayRulesTest : public ::testing::Test {
protected:
  NodeRelayRulesTest()
      : data_dir_(std::filesystem::temp_directory_path() / ("pp_node_relay_rules_" + util::GenerateUuid())) {}
  ~NodeRelayRulesTest() override {
    hub_.Free();
    runtimes_.CloseProfile();
    profile_.reset();
    secrets_.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  /** The profile opens with messaging up, and Ann, whose relay we are invited to, is a contact with a kept card. */
  void OpenInvited() {
    std::filesystem::create_directories(data_dir_);
    ASSERT_TRUE(secrets_.Initialize(data_dir_.string()));
    hub_->BindSecrets(secrets_);
    auto opened = ProfileData::Open(
        {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex},
        data_dir_.string(), "");
    ASSERT_TRUE(opened) << opened.error().message;
    profile_ = std::move(*opened);
    runtimes_.OpenProfile(*profile_);
    ASSERT_TRUE(hub_->Initialize(HubSettings{}, *profile_));
    ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
    ASSERT_TRUE(hub_->EnsureMessagingReady());

    ASSERT_TRUE(profile_->peer_cards->AddKeyCard(ann_.Card(), "directory"));
    core::DirectoryHit hit;
    hit.hit_id = ann_.account_id;
    hit.account_id = ann_.account_id;
    hit.nickname = "Ann";
    hit.ids = {{core::ContactIdKind::Account, ann_.account_id, true}};
    ASSERT_TRUE(profile_->contacts->AddFromDirectoryHit(hit));

    OurNodeRelaysStore* const kept = runtimes_.relays.NodeRelays().Store(kOwner);
    ASSERT_NE(kept, nullptr);
    OurNodeRelaysList list = kept->List();
    list.received.push_back(ReceivedInvite{.invite = RelayInvite{.relay_id = relay_id_,
                                                                 .provider = ann_.account_id,
                                                                 .invitee_account_id = Self(),
                                                                 .issued_at = now_ - 1000,
                                                                 .expires_at = now_ + kDayMs,
                                                                 .signature = "c2ln"},
                                           .link = NodeRelayLink{.peer_id = "QmNode", .relay_id = relay_id_}});
    ASSERT_TRUE(kept->Replace(list));
    runtimes_.relays.NodeRelays().AttachMesh(kOwner, std::make_shared<OneRelay>(relay_),
                                             [this](std::function<void()> task) {
                                               posted_.push_back(std::move(task)); // on a worker, later
                                             });

    RelayOffer offer{.provider = ann_.account_id,
                     .relay_id = relay_id_,
                     .retention_days = 7,
                     .max_records = 1000,
                     .max_bytes = 16777216,
                     .price_minor = kPrice,
                     .issued_at = now_ - 5000};
    offer.ext = WithRelayPayTo({}, kPayTo).value();
    auto signed_offer = SignRelayOffer(offer, AnnSigns());
    ASSERT_TRUE(signed_offer) << signed_offer.error().message;
    relay_->offers.offers = {*signed_offer};
    relay_->quote = RelayPayQuote{.state = RelayPayState::kPending,
                                  .network = kPayTo.network_id,
                                  .pay_to = kPayTo.account,
                                  .amount = kPrice,
                                  .periods = 1,
                                  .reference = PayReferenceText(PayReferenceBytes{1, 2, 3}),
                                  .expires_at = now_ + kDayMs};
  }

  std::string Self() { return profile_->identity->Get().value().account_id; }
  ProviderBytesSigner AnnSigns() const {
    return [this](const ByteVector& bytes) { return ann_.Sign(bytes); };
  }
  /** The lines about the relay in our chats, in the order they were written. */
  std::vector<NodeRelayLine> Lines() {
    std::vector<NodeRelayLine> lines;
    const std::vector<Thread> threads = profile_->threads->ListThreads().value();
    for (const Thread& thread : threads) {
      const std::vector<ThreadMessage> rows = profile_->threads->GetMessages(thread.id).value();
      for (const ThreadMessage& row : rows) {
        if (auto line = ReadNodeRelayLine(row); line && relay_pay_line::IsPayLine(row)) {
          EXPECT_EQ(line->owner, ann_.account_id);
          lines.push_back(*line);
        }
      }
    }
    return lines;
  }

  const int64_t now_ = util::NowUnixMs();
  const core::test::TestAccount ann_ = core::test::TestAccount::Make();
  const RelayId relay_id_ = RelayOf(0x21);
  std::shared_ptr<FriendsRelay> relay_ = std::make_shared<FriendsRelay>();
  std::vector<std::function<void()>> posted_;
  std::filesystem::path data_dir_;
  ProfileSecretsEngine secrets_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
};

TEST_F(NodeRelayRulesTest, WithNoProfileOpenEveryChangeSaysTheListIsClosedAndTheListsAreEmpty) {
  const auto closed = [](const auto& refused, const char* what) {
    ASSERT_FALSE(refused) << what;
    EXPECT_EQ(refused.error().message, NodeRelaysWorkflow::kClosed) << what;
  };
  closed(runtimes_.relays.NodeRelays().Add("a link", OwnerWord::NotGiven), "add");
  closed(runtimes_.relays.NodeRelays().Add("a link", OwnerWord::Mine), "add ours");
  closed(runtimes_.relays.NodeRelays().ConfirmOwner(relay_id_), "confirm owner");
  closed(runtimes_.relays.NodeRelays().Remove(relay_id_), "remove");
  closed(runtimes_.relays.NodeRelays().LinkText(relay_id_), "link text");
  closed(runtimes_.relays.NodeRelays().SetDelivery(DeliveryMode{}), "delivery");
  closed(runtimes_.relays.NodeRelays().Invite("account:a", relay_id_), "invite");
  closed(runtimes_.relays.NodeRelays().RevokeInvites("account:a", false), "revoke");
  closed(runtimes_.relays.NodeRelays().AcceptInvite(relay_id_), "accept");
  closed(runtimes_.relays.NodeRelays().DeclineInvite(relay_id_), "decline");
  closed(hub_->OwnerPay().OffersAnswer(relay_id_), "offers");
  closed(runtimes_.relays.NodeRelays().SetEnd(relay_id_, 0), "end");
  closed(runtimes_.relays.NodeRelays().SetOffer(relay_id_, RelayOffer{}, std::nullopt), "offer");
  closed(hub_->OwnerPay().Quote(relay_id_, 1), "quote");
  closed(hub_->OwnerPay().Status(relay_id_), "status");
  EXPECT_TRUE(runtimes_.relays.NodeRelays().Status().empty());
  EXPECT_TRUE(runtimes_.relays.NodeRelays().IssuedInvites(relay_id_).empty());
  EXPECT_TRUE(runtimes_.relays.NodeRelays().PendingInvites().empty());
}

TEST_F(NodeRelayRulesTest, LookingAtOurRelaysInvitesReadsThereWhoJoinedOnceMessagingIsUp) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  OurNodeRelaysStore* const kept = runtimes_.relays.NodeRelays().Store(kOwner);
  OurNodeRelaysList list = kept->List();
  list.issued.push_back(IssuedInvite{.relay_id = relay_id_,
                                     .invitee_account_id = ann_.account_id,
                                     .issued_at = now_ - 1000,
                                     .expires_at = now_ + kDayMs,
                                     .link = NodeRelayLink{.peer_id = "QmNode", .relay_id = relay_id_}});
  ASSERT_TRUE(kept->Replace(list));
  AppRuntime::Initialize(AppRuntimeConfig{});
  EXPECT_EQ(runtimes_.relays.NodeRelays().IssuedInvites(relay_id_).size(), 1u) << "as this device has them, at once";
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_->members_read, 1);
  (void)runtimes_.relays.NodeRelays().IssuedInvites(relay_id_);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_->members_read, 1) << "read lately";
  hub_->Shutdown();
  runtimes_.relays.NodeRelays().ReadInvitesSoon(std::nullopt, std::nullopt);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_->members_read, 1) << "closed: nothing read";
  AppRuntime::Shutdown();
}

// A worker's read of the invites asks whether the owner stops before it touches them: they go with the profile, and the
// next one's take their place while such a read may still be queued. (Under TSan: a read that touched them first is a
// race with the opening.)
TEST_F(NodeRelayRulesTest, OnceAskedToStopNoReadTouchesTheInvitesWhileTheProfileClosesAndTheNextOpens) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  AppRuntime::Initialize(AppRuntimeConfig{});
  hub_->RequestShutdown();
  for (int i = 0; i < 500; ++i) {
    runtimes_.relays.NodeRelays().ReadInvitesSoon(std::nullopt, std::nullopt);
  }
  hub_->Shutdown();
  runtimes_.CloseProfile();
  profile_.reset();
  auto opened = ProfileData::Open(
      {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex},
      data_dir_.string(), "");
  ASSERT_TRUE(opened) << opened.error().message;
  profile_ = std::move(*opened);
  runtimes_.OpenProfile(*profile_);
  ASSERT_TRUE(hub_->Initialize(HubSettings{}, *profile_));
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(relay_->members_read, 0);
  hub_->Shutdown();
  AppRuntime::Shutdown();
}

TEST_F(NodeRelayRulesTest, AnOffersReadWritesTheOwnersEndNoticeIntoTheChatOnce) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  ASSERT_TRUE(hub_->OwnerPay().OffersAnswer(relay_id_));
  EXPECT_TRUE(Lines().empty()) << "it does not stop: nothing to say";

  auto notice = SignRelayEndNotice(
      RelayEndNotice{
          .provider = ann_.account_id, .relay_id = relay_id_, .issued_at = now_ - 1000, .ends_at = now_ + 30 * kDayMs},
      AnnSigns());
  ASSERT_TRUE(notice) << notice.error().message;
  relay_->offers.end = *notice;
  ASSERT_TRUE(hub_->OwnerPay().OffersAnswer(relay_id_));
  ASSERT_TRUE(hub_->OwnerPay().OffersAnswer(relay_id_));
  const auto lines = Lines();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].kind, NodeRelayLineKind::NodeStops);
  EXPECT_EQ(lines[0].ends_at, now_ + 30 * kDayMs);
}

TEST_F(NodeRelayRulesTest, AQuoteWritesItsCardAndAStatusWhatItSays) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  auto quote = hub_->OwnerPay().Quote(relay_id_, 1);
  ASSERT_TRUE(quote) << quote.error().message;
  EXPECT_FALSE(quote->request_text.empty());
  auto lines = Lines();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].kind, NodeRelayLineKind::PayCard);
  EXPECT_TRUE(lines[0].payable) << "a payment request came with it";

  relay_->quote.state = RelayPayState::kCredited;
  relay_->quote.received = kPrice;
  relay_->quote.paid_until = now_ + 60 * kDayMs;
  ASSERT_TRUE(hub_->OwnerPay().Status(relay_id_));
  lines = Lines();
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0].card_state, NodePayCardState::Credited) << "the card, in place";
  EXPECT_FALSE(lines[0].payable);
  EXPECT_EQ(lines[1].kind, NodeRelayLineKind::PaySeen);
}

TEST_F(NodeRelayRulesTest, ARefusalAndAnAnswerThatRevokedUsWriteNoLine) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  relay_->refused = true;
  auto refused = hub_->OwnerPay().Status(relay_id_);
  ASSERT_TRUE(refused) << refused.error().message;
  EXPECT_EQ(refused->outcome, RelayPayQuoteOutcome::kPaymentUnavailable);
  relay_->refused = false;
  OurNodeRelaysStore* const kept = runtimes_.relays.NodeRelays().Store(kOwner);
  ASSERT_TRUE(kept->Update([this](OurNodeRelaysList& list) -> Roe<bool> {
    list.relays.push_back(
        OurNodeRelay{.relay_id = relay_id_, .peer_id = "QmNode", .owner = ann_.account_id, .joined_by = now_ - 1000});
    return true;
  })) << "we are in by the invite";
  runtimes_.relays.NodeRelays().AttachMesh(kOwner, std::make_shared<OneRelay>(relay_),
                                           [this](std::function<void()> task) { posted_.push_back(std::move(task)); });
  posted_.clear();
  relay_->membership = RelayMembership::kRevoked;
  auto revoked = hub_->OwnerPay().Status(relay_id_);
  ASSERT_TRUE(revoked) << revoked.error().message;
  EXPECT_TRUE(revoked->revoked);
  EXPECT_TRUE(revoked->quote.HasQuote()) << "the quote of before comes with it";
  EXPECT_TRUE(Lines().empty()) << "the relay still ours here: its going runs on a worker";
  EXPECT_EQ(posted_.size(), 1u);
}

// Said of a registration the relay holds from before; we are in by none of its invites now.
TEST_F(NodeRelayRulesTest, TheQuoteForAnInviteNotJoinedYetIsReadAsAnyWhateverTheRelaySaysOfBefore) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  relay_->membership = RelayMembership::kRevoked;
  auto quote = hub_->OwnerPay().Quote(relay_id_, 1);
  ASSERT_TRUE(quote) << quote.error().message;
  EXPECT_FALSE(quote->revoked);
  EXPECT_FALSE(quote->request_text.empty());
  const auto lines = Lines();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].kind, NodeRelayLineKind::PayCard);
  EXPECT_TRUE(lines[0].payable);
  EXPECT_TRUE(posted_.empty()) << "the invite stays";
}

// A Join on an invite newer than the one we are in by: what the relay says of that one ends no newer one.
TEST_F(NodeRelayRulesTest, AJoinWhoseRelaySaysTheEarlierMembershipWasRevokedKeepsTheNewerInvite) {
  ASSERT_NO_FATAL_FAILURE(OpenInvited());
  OurNodeRelaysStore* const kept = runtimes_.relays.NodeRelays().Store(kOwner);
  ASSERT_TRUE(kept->Update([this](OurNodeRelaysList& list) -> Roe<bool> {
    list.relays.push_back(
        OurNodeRelay{.relay_id = relay_id_, .peer_id = "QmNode", .owner = ann_.account_id, .joined_by = now_ - 2000});
    return true;
  }));
  runtimes_.relays.NodeRelays().AttachMesh(kOwner, std::make_shared<OneRelay>(relay_),
                                           [this](std::function<void()> task) { posted_.push_back(std::move(task)); });
  relay_->membership = RelayMembership::kRevoked;
  const auto joined = runtimes_.relays.NodeRelays().AcceptInvite(relay_id_);
  ASSERT_FALSE(joined) << "the relay is listed still: its going runs on a worker";
  EXPECT_EQ(joined.error().message, RelayListProblemCode(RelayListProblem::AlreadyListed));
  EXPECT_NE(kept->List().InviteTo(relay_id_), nullptr);
}

} // namespace
} // namespace pp::messaging
