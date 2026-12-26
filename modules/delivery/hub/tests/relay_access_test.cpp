// Our relays before a profile opens (or after it closed): nothing is there, and what is asked of it says so instead of
// dereferencing null; what it asks of the account's registrations goes to the one its owner hands it (or none).
#include "delivery/hub/RelayAccess.h"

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
  EXPECT_EQ(relays.Pins(), nullptr);
  EXPECT_EQ(relays.MyRelays(), nullptr);
  EXPECT_EQ(relays.Store(), nullptr);
  EXPECT_TRUE(relays.OurRelayOrigins().empty());
  EXPECT_TRUE(relays.OtherRelayPushDevices().empty());
  EXPECT_TRUE(relays.LockerRelays().list.empty());
  EXPECT_FALSE(relays.HasDirectory());
  EXPECT_EQ(relays.Relay(), nullptr);
  EXPECT_EQ(relays.PushDevices(), nullptr);
  EXPECT_EQ(relays.BlobClient(), nullptr);
  ASSERT_FALSE(relays.Status());
  EXPECT_EQ(relays.Status().error().message, MyRelaysWorkflow::kClosed);
  EXPECT_EQ(ErrorOf(relays.Add("https://relay.example#relay:x")), MyRelaysWorkflow::kClosed);
  EXPECT_EQ(ErrorOf(relays.Remove("https://relay.example")), MyRelaysWorkflow::kClosed);
  EXPECT_EQ(ErrorOf(relays.MakePreferred("https://relay.example")), MyRelaysWorkflow::kClosed);
}

TEST(OurRelaysTest, TheRegistrationClientIsNeverNullAndRefusesWhenNoneIsConfigured) {
  RelayAccess relays;
  const std::shared_ptr<IRegistrationClient> held = relays.Registration();
  ASSERT_NE(held, nullptr);
  EXPECT_EQ(held->Audience(), nullptr) << "nothing is signed for no relay";
  EXPECT_FALSE(held->StartRegistration("pk", "name"));
  EXPECT_EQ(held, relays.Registration()) << "the same stand-in each time";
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
  relays.SetPorts({.messaging_ready = []() { return true; }, .registrations = &registrations});
  EXPECT_TRUE(relays.MessagingReady());
  EXPECT_EQ(relays.RegisteredAccountId(), "account:me") << "the account's, asked of the registrations";
  EXPECT_TRUE(relays.OtherRelayPushDevices().empty()) << "no relay of ours yet: none to bind";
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
    relays.SetPorts({.account_id = []() { return std::string("account:me"); }});
    RelayAccess::Settings settings;
    settings.relay.base_url = origin;
    settings.relay.relay_id = org.Id().ToString();
    relays.Open(settings, dir.string(), {});
    relays.ApplyClients(settings);
    EXPECT_TRUE(relays.StoreRelays().empty()) << "no certificate held yet";
    ASSERT_NE(relays.Pins(), nullptr);
    ASSERT_TRUE(relays.Pins()->Expect(origin, org.Id()));
    ASSERT_TRUE(relays.Pins()->OfferCertificate(org.Id(), org.Certificate(1, {origin}, 0x33), "the build"));

    const auto stores = relays.StoreRelays();
    ASSERT_EQ(stores.size(), 1u);
    EXPECT_EQ(stores[0].relay_id, org.Id());
    EXPECT_TRUE(stores[0].ours);
    const auto reach = relays.StoreReachOf(org.Id());
    ASSERT_TRUE(reach);
    ASSERT_TRUE(reach->https);
    EXPECT_EQ(reach->https->base_url, origin);
    EXPECT_FALSE(reach->https->public_only) << "the deployment's";
    EXPECT_EQ(reach->account_id, "account:me");
    EXPECT_EQ(reach->opener, nullptr);
    EXPECT_FALSE(relays.StoreReachOf(test::TestRelay(0x24).Id())) << "a relay nobody here uses";
    relays.CloseWorkflows();
    relays.CloseClients();
    EXPECT_TRUE(relays.StoreRelays().empty());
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
    relays.Open(settings, dir.string(), {});
    relays.ApplyClients(settings);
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
      ASSERT_TRUE(relays.Pins()->OfferCertificate(world.relay_id, Base64Encode(blob.value()), "a test"));
    };
    ASSERT_TRUE(relays.Pins()->Expect(origin, world.relay_id));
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
    relays.CloseWorkflows();
    relays.CloseClients();
  }
  std::filesystem::remove_all(dir);
}

} // namespace
} // namespace pp::delivery
