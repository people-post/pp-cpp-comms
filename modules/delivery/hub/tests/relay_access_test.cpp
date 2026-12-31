// Our relays before a profile opens (or after it closed): nothing is there, and what is asked of it says so instead of
// dereferencing null; what it asks of the account's registrations goes to the one its owner hands it (or none).
#include "delivery/hub/RelayAccess.h"

#include "delivery/hub/OwnerKey.h"
#include "core/net/certificate/tests/ReceiptTestKeys.h"
#include "core/net/testing/TestRelayCertificates.h"

#include <gtest/gtest.h>

#include "common/Utilities.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

std::string ErrorOf(const Roe<void>& result) {
  return result ? std::string() : result.error().message;
}

TEST(OurRelaysTest, BeforeTheProfileOpensNothingIsThereAndChangesAreRefused) {
  RelayAccess relays;
  EXPECT_EQ(relays.Pins(kOwner), nullptr);
  EXPECT_EQ(relays.MyRelays(kOwner), nullptr);
  EXPECT_EQ(relays.Store(kOwner), nullptr);
  EXPECT_TRUE(relays.OurRelayOrigins().empty());
  EXPECT_TRUE(relays.OtherRelayPushDevices(kOwner).empty());
  EXPECT_TRUE(relays.LockerRelays().list.empty());
  EXPECT_FALSE(relays.HasDirectory());
  EXPECT_EQ(relays.Relay(kOwner), nullptr);
  EXPECT_EQ(relays.PushDevices(kOwner), nullptr);
  EXPECT_EQ(relays.BlobClient(kOwner), nullptr);
  ASSERT_FALSE(relays.Status());
  EXPECT_EQ(relays.Status().error().message, MyRelaysWorkflow::kClosed);
  EXPECT_EQ(ErrorOf(relays.Add("https://relay.example#relay:x")), MyRelaysWorkflow::kClosed);
  EXPECT_EQ(ErrorOf(relays.Remove("https://relay.example")), MyRelaysWorkflow::kClosed);
  EXPECT_EQ(ErrorOf(relays.MakePreferred("https://relay.example")), MyRelaysWorkflow::kClosed);
}

TEST(OurRelaysTest, TheRegistrationClientIsNeverNullAndRefusesWhenNoneIsConfigured) {
  RelayAccess relays;
  const std::shared_ptr<IRegistrationClient> held = relays.Registration(kOwner);
  ASSERT_NE(held, nullptr);
  EXPECT_EQ(held->Audience(), nullptr) << "nothing is signed for no relay";
  const SignedRelayCommand signed_command{.audience = "QmRelay", .timestamp = 1, .signature = "sig"};
  EXPECT_FALSE(held->UpdateNickname("New name", signed_command, "account:me"));
  EXPECT_FALSE(held->StartRegistration("pk", "name"));
  EXPECT_FALSE(held->FinishRegistration("challenge", "pk", "name", signed_command));
  EXPECT_FALSE(held->RevokeRegistration("account:me", "reg-1", signed_command));
  EXPECT_EQ(held, relays.Registration(kOwner)) << "the same stand-in each time";
}

// The AI service key is renewed at the org's relay alone: the preferred relay's client when that is the org's, else the
// one of ours there; none when the org's relay is not ours.
TEST(OurRelaysTest, TheAiKeysRegistrationIsOursAtTheOrgsRelayOrNone) {
  const auto dir = std::filesystem::temp_directory_path() / ("pp_relay_access_key_" + pp::util::GenerateUuid());
  std::filesystem::create_directories(dir);
  {
    const std::string org = "https://org.example/api/relay";
    const std::string other = "https://other.example/api/relay";
    RelayAccess relays;
    EXPECT_EQ(relays.LlmKeyRegistration(kOwner), nullptr) << "no relay yet: the stand-in gives no key";
    RelayAccess::Settings settings;
    settings.relay.base_url = org;
    settings.relay.relay_id = test::TestRelay(0x23).Id().ToString();
    relays.Open(kOwner, settings, dir.string(), {});
    OurRelaysStore* const store = relays.Store(kOwner);
    ASSERT_NE(store, nullptr);
    relays.ApplyClients(kOwner, settings);
    ASSERT_NE(relays.LlmKeyRegistration(kOwner), nullptr);
    EXPECT_EQ(relays.LlmKeyRegistration(kOwner), relays.Registration(kOwner)) << "the preferred relay is the org's";

    auto both = WithRelayAdded(store->List(), other, test::TestRelay(0x24).Id());
    ASSERT_TRUE(both) << both.error().message;
    auto preferred = WithRelayPreferred(*both, other);
    ASSERT_TRUE(preferred) << preferred.error().message;
    ASSERT_TRUE(store->Replace(*preferred));
    relays.ApplyClients(kOwner, settings);
    const std::shared_ptr<IRegistrationClient> second = relays.LlmKeyRegistration(kOwner);
    ASSERT_NE(second, nullptr);
    EXPECT_TRUE(SameRelay(second->BaseUrl(), org));
    EXPECT_TRUE(SameRelay(relays.Registration(kOwner)->BaseUrl(), other));

    auto left = WithRelayRemoved(*preferred, org);
    ASSERT_TRUE(left) << left.error().message;
    auto two = WithRelayAdded(*left, "https://third.example/api/relay", test::TestRelay(0x25).Id());
    ASSERT_TRUE(two) << two.error().message;
    ASSERT_TRUE(store->Replace(*two));
    relays.ApplyClients(kOwner, settings);
    EXPECT_EQ(relays.LlmKeyRegistration(kOwner), nullptr) << "two relays of ours, neither the org's";
    relays.CloseWorkflows(kOwner);
    relays.CloseClients(kOwner);
  }
  std::filesystem::remove_all(dir);
}

// The account's registrations as the owner hands them over: only the Account ID is read here.
class FixedRegistrations final : public AccountRegistrations {
public:
  std::string RegisteredAccountId() override { return "account:me"; }
  bool RegisteredAt(const std::string&) override { return true; }
  void NotRegisteredAt(const std::string&) override {}
  void RegisterOnOtherRelaysSoon() override {}
  Roe<void> Leave(const std::string&) override { return {}; }
  void Rejoin(const std::string&) override {}
};

TEST(OurRelaysTest, WithoutPortsMessagingIsNotUpAndNoAccountIsRegistered) {
  RelayAccess relays;
  EXPECT_FALSE(relays.MessagingReady());
  EXPECT_TRUE(relays.RegisteredAccountId().empty());
  FixedRegistrations registrations;
  relays.SetPorts(kOwner, {.messaging_ready = []() { return true; }, .registrations = &registrations});
  EXPECT_TRUE(relays.MessagingReady());
  EXPECT_EQ(relays.RegisteredAccountId(), "account:me") << "the account's, asked of the registrations";
  EXPECT_TRUE(relays.OtherRelayPushDevices(kOwner).empty()) << "no relay of ours yet: none to bind";
  EXPECT_TRUE(relays.SyncPushDevices()) << "nor any error for it";
}

// The stores a device may ask unasked, by relay id: the relay the app comes with, once its certificate proves its id.
TEST(OurRelaysTest, TheAppsRelayGivesItsStoreOnceItProvesItsId) {
  const auto dir = std::filesystem::temp_directory_path() / ("pp_relay_access_stores_" + pp::util::GenerateUuid());
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  {
    const std::string origin = "https://org.example/api/relay";
    const test::TestRelay org(0x23);
    RelayAccess relays;
    relays.SetPorts(kOwner, {.account_id = []() { return std::string("account:me"); }});
    RelayAccess::Settings settings;
    settings.relay.base_url = origin;
    settings.relay.relay_id = org.Id().ToString();
    relays.Open(kOwner, settings, dir.string(), {});
    relays.ApplyClients(kOwner, settings);
    EXPECT_TRUE(relays.StoreRelays().empty()) << "no certificate held yet";
    ASSERT_NE(relays.Pins(kOwner), nullptr);
    ASSERT_TRUE(relays.Pins(kOwner)->Expect(origin, org.Id()));
    ASSERT_TRUE(relays.Pins(kOwner)->OfferCertificate(org.Id(), org.Certificate(1, {origin}, 0x33), "the build"));

    const auto stores = relays.StoreRelays();
    ASSERT_EQ(stores.size(), 1u);
    EXPECT_EQ(stores[0].relay_id, org.Id());
    EXPECT_TRUE(stores[0].ours);
    const auto reach = relays.StoreReachOf(kOwner, org.Id());
    ASSERT_TRUE(reach);
    ASSERT_TRUE(reach->https);
    EXPECT_EQ(reach->https->base_url, origin);
    EXPECT_FALSE(reach->https->public_only) << "the deployment's";
    EXPECT_EQ(reach->account_id, "account:me");
    EXPECT_EQ(reach->opener, nullptr);
    EXPECT_FALSE(relays.StoreReachOf(kOwner, test::TestRelay(0x24).Id())) << "a relay nobody here uses";
    relays.CloseWorkflows(kOwner);
    relays.CloseClients(kOwner);
    EXPECT_TRUE(relays.StoreRelays().empty());
  }
  std::filesystem::remove_all(dir);
}

// A listed node relay is an account's when its card lists the relay and the certificate kept with the relay names the
// account: each half alone, and what cannot be read, is no.
TEST(OurRelaysTest, ANodeRelayIsAnAccountsWhenItsCardAndTheKeptCertificateNameEachOther) {
  const auto dir = std::filesystem::temp_directory_path() / ("pp_relay_access_owned_" + pp::util::GenerateUuid());
  std::filesystem::create_directories(dir);
  {
    const test::ReceiptWorld world;
    const AccountCard card = world.ProviderCard();
    const AccountCard others_card = world.other.Card({world.other.Device()}, card.ext);
    /** The answer for `asked` about the relay listed as `relay_id` with `certificate_b64`. */
    const auto owned_as = [&](const RelayId& relay_id, const std::string& certificate_b64, const AccountCard& asked) {
      {
        OurNodeRelaysStore nodes(dir.string());
        nodes.Load();
        OurNodeRelaysList list;
        list.relays.push_back(OurNodeRelay{.relay_id = relay_id,
                                           .peer_id = "QmNode",
                                           .owner = world.provider.account_id,
                                           .certificate_b64 = certificate_b64});
        EXPECT_TRUE(nodes.Replace(list));
      }
      NodeRelayAccess access;
      access.Open(kOwner, dir.string(), {});
      const bool answer = access.OwnedBothWays(relay_id, asked);
      EXPECT_FALSE(access.OwnedBothWays(test::TestRelay(0x29).Id(), asked)) << "a relay that is not listed";
      access.Close(kOwner);
      return answer;
    };
    const auto owned = [&](const std::string& certificate_b64, const AccountCard& asked) {
      return owned_as(world.relay_id, certificate_b64, asked);
    };
    const auto certificate = [&world](const std::string& owner, const int64_t expires_at = 0) {
      return Base64Encode(world.CertificateBlob(1, owner, expires_at));
    };
    const std::string kept = certificate(world.provider.account_id);
    EXPECT_TRUE(owned(kept, card));
    EXPECT_FALSE(owned(kept, world.ProviderCard(/*lists_relay=*/false))) << "the card does not list it";
    EXPECT_FALSE(owned(kept, others_card)) << "another account's card lists it: the certificate names someone else";
    EXPECT_FALSE(owned(certificate(world.other.account_id), card))
        << "the certificate names another account, whatever the row says";
    EXPECT_TRUE(owned(certificate(world.other.account_id), others_card)) << "the certificate counts, not the row";
    EXPECT_FALSE(owned("", card)) << "no certificate kept";
    EXPECT_FALSE(owned("Y2VydA==", card)) << "one that does not read";
    EXPECT_FALSE(owned(certificate(world.provider.account_id, pp::util::NowUnixMs() - 1), card)) << "one that expired";
    const RelayId second = test::TestRelay(0x24).Id();
    const AccountCard lists_both =
        world.provider.Card({world.provider.Device()}, WithOwnedRelays({}, {world.relay_id, second}).value());
    EXPECT_TRUE(owned(kept, lists_both));
    EXPECT_FALSE(owned_as(second, kept, lists_both)) << "the certificate of the account's other relay";
    EXPECT_FALSE(owned(kept, AccountCard{})) << "a card of no account";
    EXPECT_FALSE(NodeRelayAccess().OwnedBothWays(world.relay_id, card)) << "no profile open";
  }
  std::filesystem::remove_all(dir);
}

// Which provider's registrar a relay of ours is: an https relay's when its certificate and its owner's card name each
// other, a node relay's the owner it was added under. Neither half alone, and no relay's own word.
TEST(OurRelaysTest, ARelaysProviderIsKnownWhenBothSidesNameEachOther) {
  const auto dir = std::filesystem::temp_directory_path() / ("pp_relay_access_provider_" + pp::util::GenerateUuid());
  std::filesystem::create_directories(dir);
  {
    const test::ReceiptWorld world;
    const std::string origin = "https://relay.example/api/relay";
    const RelayId node_id = test::TestRelay(0x24).Id();
    {
      OurNodeRelaysStore nodes(dir.string());
      nodes.Load();
      OurNodeRelaysList list;
      list.relays.push_back(OurNodeRelay{.relay_id = node_id, .peer_id = "QmNode", .owner = world.other.account_id});
      ASSERT_TRUE(nodes.Replace(list));
    }
    RelayAccess relays;
    RelayAccess::Settings settings;
    settings.relay.base_url = origin;
    settings.relay.relay_id = world.relay_id.ToString();
    relays.Open(kOwner, settings, dir.string(), {});
    relays.ApplyClients(kOwner, settings);
    std::optional<AccountCard> card = world.ProviderCard();
    const auto card_of = [&card, &world](const std::string& account) {
      return account == world.provider.account_id ? card : std::nullopt;
    };
    EXPECT_EQ(relays.ProviderOf(origin, card_of), "") << "no certificate held yet";
    const auto offer = [&](const uint64_t sequence, const pp::ExtArea& ext) {
      RelayCertificateBody body{.founding = world.operators,
                                .changes = {},
                                .sequence = sequence,
                                .issued_at = test::kReceiptNowMs - test::kReceiptDayMs,
                                .origins = {origin},
                                .transport_key = world.relay_transport.Typed(),
                                .signing_key = world.relay_signing.Typed(),
                                .ext = ext};
      const auto blob = SignRelayCertificate(
          body, {OperatorSigner{.signer_index = 0, .secret_key = world.relay_operator.signing.secret_key}});
      ASSERT_TRUE(relays.Pins(kOwner)->OfferCertificate(world.relay_id, Base64Encode(blob.value()), "a test"));
    };
    ASSERT_TRUE(relays.Pins(kOwner)->Expect(origin, world.relay_id));
    offer(1, {});
    EXPECT_EQ(relays.ProviderOf(origin, card_of), "") << "its certificate names no owner";
    offer(2, WithRelayOwner({}, world.provider.account_id).value());
    EXPECT_EQ(relays.ProviderOf(origin, card_of), world.provider.account_id);
    EXPECT_EQ(relays.ProviderOf(origin, {}), "");
    card = world.ProviderCard(/*lists_relay=*/false);
    EXPECT_EQ(relays.ProviderOf(origin, card_of), "") << "the owner it names does not name it";
    card.reset();
    EXPECT_EQ(relays.ProviderOf(origin, card_of), "") << "no card of theirs here";
    EXPECT_EQ(relays.ProviderOf("https://other.example/api/relay", card_of), "") << "not ours";

    EXPECT_EQ(relays.ProviderOf(NodeRelayKey(node_id), card_of), world.other.account_id);
    EXPECT_EQ(relays.ProviderOf(NodeRelayKey(world.relay_id), card_of), "") << "not a node relay of ours";
    relays.CloseWorkflows(kOwner);
    relays.CloseClients(kOwner);
  }
  std::filesystem::remove_all(dir);
}

} // namespace
} // namespace pp::delivery
