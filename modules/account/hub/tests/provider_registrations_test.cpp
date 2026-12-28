// The account's registrations (today at our relays): before the profile opens nothing is there and what is asked says
// so; register and finish are refused until the profile is open and messaging up, and write nothing; the preferred
// relay's lost registration is made again only when we believe it current, at once, then after a backoff; a preferred
// change renews whatever the auto-renew preference; our other relays' registrations open and close with the profile. No
// relay is configured: the preferred relay's client is the stand-in that refuses.
#include "account/hub/ProviderRegistrations.h"

#include "delivery/hub/OwnerKey.h"
#include "delivery/hub/RelayAccess.h"
#include "core/net/certificate/tests/ReceiptTestKeys.h"
#include "core/crypto/CryptoConstants.h"
#include "core/net/testing/TestRelayCertificates.h"
#include "core/sockets/testing/ScriptedHttpServer.h"
#include "core/error/AppError.h"
#include "common/Logger.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "account/types/Names.h"

namespace pp::account {
namespace {

/** Collects every line of the loggers it is added to (handlers cannot be removed: kept for the process). */
struct Lines : logging::Handler {
  void emit(logging::Level, const std::string&, const std::string& message) override {
    std::lock_guard lock(mu);
    all += message + "\n";
  }
  std::string Text() {
    std::lock_guard lock(mu);
    return all;
  }
  void Clear() {
    std::lock_guard lock(mu);
    all.clear();
  }
  std::mutex mu;
  std::string all;
};

std::shared_ptr<Lines> CapturedLines() {
  static const std::shared_ptr<Lines> lines = []() {
    auto made = std::make_shared<Lines>();
    logging::getLogger("ProviderRegistrations").addHandler(made);
    return made;
  }();
  lines->Clear();
  return lines;
}

void ExpectPinRequired(const Error& error, const std::string& message) {
  EXPECT_EQ(AppError::CategoryOf(error), ErrorCategory::Pin);
  EXPECT_EQ(error.code, static_cast<int32_t>(Err::Pin::Required));
  EXPECT_EQ(error.message, message);
}

class ProviderRegistrationsTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("pp_provider_registrations_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    identity_ = std::make_unique<IdentityStore>(dir_.string(), "test-profile");
    ASSERT_TRUE(static_cast<bool>(identity_->SetDek(ByteVector(kDataEncryptionKeySize, 7))));
    ASSERT_TRUE(static_cast<bool>(identity_->LoadOrCreate()));
  }
  void TearDown() override {
    registrations_.Close(kOwner);
    identity_.reset();
    std::filesystem::remove_all(dir_);
  }

  /** The profile open and messaging up, as the hub answers once unlocked. */
  void Ready(std::function<std::optional<AccountCard>(const std::string&)> kept_card = {}) {
    registrations_.SetPorts(kOwner, {.initialized = []() { return true; },
                                     .messaging_ready = []() { return true; },
                                     .identity = [this]() { return identity_.get(); },
                                     .card = [this]() { return card_; },
                                     .kept_card = std::move(kept_card)});
  }

  /** The identity registered at the preferred relay, not near its expiry. */
  void RegisteredThere() {
    LocalIdentity identity = identity_->Get().value();
    identity.registered = true;
    identity.registration_expires_at = "2099-01-01T00:00:00.000Z";
    ASSERT_TRUE(static_cast<bool>(identity_->Update(identity)));
  }

  /** As our relays reach it: what a relay said, a relay leaving. */
  AccountRegistrations& AsOurRelays() { return registrations_; }

  std::filesystem::path dir_;
  std::unique_ptr<IdentityStore> identity_;
  RegistrationPublishOpts card_;
  RelayAccess relays_;
  ProviderRegistrations registrations_{relays_};
};

TEST_F(ProviderRegistrationsTest, BeforeTheProfileOpensNothingIsThere) {
  EXPECT_EQ(registrations_.OtherRelayRegistrations(kOwner), nullptr);
  EXPECT_TRUE(registrations_.RegisteredAccountId().empty());
  EXPECT_FALSE(registrations_.RegisteredAt("https://b.example"));
  EXPECT_TRUE(static_cast<bool>(AsOurRelays().Leave("https://b.example"))) << "nothing of ours there to revoke";
  EXPECT_FALSE(registrations_.PreferredRegistrationRecord().has_value());
  EXPECT_FALSE(registrations_.RegistrationCard().account_card.has_value()) << "no card to carry";
  registrations_.WireOtherRelays(kOwner); // no workflow, no relays: nothing happens
  EXPECT_TRUE(registrations_.RegistrationBackendUrl().empty()) << "no relay configured";
  RegistrationResult result;
  result.success = true;
  for (const std::string& refused : {registrations_.FinishAndPersistRegistration("Nick").error().message,
                                     registrations_.MaybeAutoRenewRegistrationNetworkOnly(true).error().message,
                                     registrations_.PersistRegistrationRenewal(result, "account:a").error().message,
                                     registrations_.UpdateRegisteredNickname("Nick").error().message}) {
    EXPECT_EQ(refused, "no identity");
  }
}

TEST_F(ProviderRegistrationsTest, OurOtherRelaysRegistrationsOpenAndCloseWithTheProfile) {
  registrations_.Open(kOwner, *identity_, dir_.string());
  const auto opened = registrations_.OtherRelayRegistrations(kOwner);
  ASSERT_NE(opened, nullptr);
  registrations_.Open(kOwner, *identity_, dir_.string()); // a reset: the old one is closed and replaced
  const auto reopened = registrations_.OtherRelayRegistrations(kOwner);
  ASSERT_NE(reopened, nullptr);
  EXPECT_NE(reopened, opened);
  EXPECT_TRUE(opened->Due(0).empty()) << "closed: nothing is due";
  registrations_.Close(kOwner);
  EXPECT_EQ(registrations_.OtherRelayRegistrations(kOwner), nullptr);
}

// A registration that answered a provider receipt (pp-specs PROVIDER_RECEIPT.md) has it kept with the profile, in
// provider_receipts.json, when it names the provider the relay is a registrar of: it opens and closes with the profile,
// and is there again after a restart. One naming another provider is not kept, nor one from a relay of no known provider.
TEST_F(ProviderRegistrationsTest, AReceiptIsKeptWithTheProfileFromItsProvidersRelayOnly) {
  const pp::core::test::ReceiptWorld world;
  const std::string origin = "https://relay.example/api/relay";
  RelayAccess::Settings settings;
  settings.relay.base_url = origin;
  settings.relay.relay_id = world.relay_id.ToString();
  relays_.Open(kOwner, settings, dir_.string(), {});
  relays_.ApplyClients(kOwner, settings);
  ASSERT_TRUE(relays_.Pins(kOwner)->Expect(origin, world.relay_id));
  std::optional<AccountCard> card;
  Ready([&card, &world](const std::string& account) {
    return account == world.provider.account_id ? card : std::nullopt;
  });
  EXPECT_EQ(registrations_.Receipts(kOwner), nullptr) << "before the profile opens";
  registrations_.Open(kOwner, *identity_, dir_.string());
  ASSERT_NE(registrations_.Receipts(kOwner), nullptr);
  const auto finish_with = [this](const pp::core::test::SeededKey& provider) {
    RegistrationResult result;
    result.success = true;
    result.account_id = identity_->Get().value().account_id;
    result.receipt = ProviderReceiptToJson(IssueProviderReceipt(ProviderReceiptTerms{.provider = provider.account_id,
                                                                                     .account_id = result.account_id,
                                                                                     .issued_at = util::NowUnixMs()},
                                                                provider.Signer())
                                               .value());
    ASSERT_TRUE(static_cast<bool>(registrations_.FinishRegistration(result, result.account_id)));
  };
  finish_with(world.provider);
  EXPECT_TRUE(registrations_.Receipts(kOwner)->Held().empty()) << "nobody named as this relay's provider";

  RelayCertificateBody body{.founding = world.operators,
                            .changes = {},
                            .sequence = 1,
                            .issued_at = 1,
                            .origins = {origin},
                            .transport_key = world.relay_transport.Typed(),
                            .signing_key = world.relay_signing.Typed(),
                            .ext = WithRelayOwner({}, world.provider.account_id).value()};
  const auto blob = SignRelayCertificate(
      body, {OperatorSigner{.signer_index = 0, .secret_key = world.relay_operator.signing.secret_key}});
  ASSERT_TRUE(relays_.Pins(kOwner)->OfferCertificate(world.relay_id, Base64Encode(blob.value()), "a test"));
  card = world.ProviderCard();
  finish_with(world.other);
  EXPECT_TRUE(registrations_.Receipts(kOwner)->Held().empty()) << "another provider's";
  finish_with(world.provider);
  ASSERT_EQ(registrations_.Receipts(kOwner)->Held().size(), 1u);
  EXPECT_EQ(registrations_.Receipts(kOwner)->Held()[0].receipt.provider, world.provider.account_id);
  EXPECT_EQ(registrations_.Receipts(kOwner)->Held()[0].registrar, origin);

  registrations_.Close(kOwner);
  EXPECT_EQ(registrations_.Receipts(kOwner), nullptr);
  registrations_.Open(kOwner, *identity_, dir_.string());
  EXPECT_EQ(registrations_.Receipts(kOwner)->Held().size(), 1u) << "kept in the profile";
  registrations_.Close(kOwner);
  relays_.CloseWorkflows(kOwner);
  relays_.CloseClients(kOwner);
}

TEST_F(ProviderRegistrationsTest, RegisterAndFinishAreRefusedUntilTheProfileIsOpenAndWriteNothing) {
  const std::string nickname = identity_->Get().value().nickname;
  auto job = registrations_.BeginRegistration("Nick");
  ASSERT_FALSE(static_cast<bool>(job));
  ExpectPinRequired(job.error(), "Messaging hub not initialized");
  RegistrationResult result;
  result.success = true;
  result.account_id = identity_->Get().value().account_id;
  auto finished = registrations_.FinishRegistration(result, result.account_id);
  ASSERT_FALSE(static_cast<bool>(finished));
  ExpectPinRequired(finished.error(), "Messaging hub not initialized");
  auto registered = registrations_.RegisterIdentity("Nick");
  ASSERT_FALSE(static_cast<bool>(registered));
  ExpectPinRequired(registered.error(), "Messaging hub not initialized");

  registrations_.SetPorts(kOwner,
                          {.initialized = []() { return true; }, .identity = [this]() { return identity_.get(); }});
  auto locked = registrations_.BeginRegistration("Nick");
  ASSERT_FALSE(static_cast<bool>(locked));
  ExpectPinRequired(locked.error(), "Unlock profile PIN to register");
  auto locked_finish = registrations_.FinishRegistration(result, result.account_id);
  ASSERT_FALSE(static_cast<bool>(locked_finish));
  ExpectPinRequired(locked_finish.error(), "Unlock profile PIN to register");
  EXPECT_EQ(identity_->Get().value().nickname, nickname) << "nothing written";
  EXPECT_FALSE(identity_->Get().value().registered);
}

TEST_F(ProviderRegistrationsTest, ABeginSavesTheNicknameAndTheRunWithoutARelayIsAnError) {
  Ready();
  auto job = registrations_.BeginRegistration("Nick");
  ASSERT_TRUE(static_cast<bool>(job)) << job.error().message;
  EXPECT_EQ(identity_->Get().value().nickname, "Nick") << "saved first";
  EXPECT_EQ(job->account_id, identity_->Get().value().account_id);
  EXPECT_FALSE(static_cast<bool>(ProviderRegistrations::RunRegistration(*job))) << "no relay configured";
}

// The AI service key is renewed at the org's relay and kept in the identity; a page is told by name when that relay is
// not ours, and the key it holds stays.
TEST_F(ProviderRegistrationsTest, TheAiKeyIsRenewedAtTheOrgsRelayAndKeptInTheIdentity) {
  auto refused = registrations_.RenewLlmKey();
  ASSERT_FALSE(static_cast<bool>(refused)) << "no profile open";
  EXPECT_NE(refused.error().message, ProviderRegistrations::kOrgRelayNotOurs);

  Ready();
  RegisteredThere();
  LocalIdentity identity = identity_->Get().value();
  identity.backend_llm_api_key = "ppl1.old";
  ASSERT_TRUE(static_cast<bool>(identity_->Update(identity)));
  refused = registrations_.RenewLlmKey();
  ASSERT_FALSE(static_cast<bool>(refused));
  EXPECT_EQ(refused.error().message, ProviderRegistrations::kOrgRelayNotOurs);
  EXPECT_EQ(identity_->Get().value().backend_llm_api_key.Reveal(), "ppl1.old");

  core::test::ScriptedHttpServer server;
  std::atomic<bool> gives{false};
  server.SetHandler([&gives](const core::test::ScriptedHttpServer::Request& request) {
    if (request.target != "/api/llm/v1/token/renew" || !gives) {
      return core::test::ScriptedHttpServer::Reply{.status = 503, .headers = {}, .body = "{}"};
    }
    return core::test::ScriptedHttpServer::Reply{
        .status = 200,
        .headers = {},
        .body = R"({"llm_token":"ppl1.new","llm_token_expires_at":"2099-01-15T00:00:00.000Z"})"};
  });
  const test::TestRelay org(0x23);
  RelayAccess::Settings settings;
  settings.relay.base_url = server.Origin();
  settings.relay.relay_id = org.Id().ToString();
  settings.llm_token_url = server.Origin() + "/api/llm/v1";
  settings.developer_relays = true; // the scripted relay is on loopback
  relays_.Open(kOwner, settings, dir_.string(), {});
  relays_.AllowLocalRelays(kOwner, true);
  relays_.ApplyClients(kOwner, settings);
  ASSERT_TRUE(relays_.Pins(kOwner)->Expect(server.Origin(), org.Id()));
  ASSERT_TRUE(relays_.Pins(kOwner)->OfferCertificate(org.Id(), org.Certificate(1, {server.Origin()}, 0x33), "a test"));

  refused = registrations_.RenewLlmKey();
  ASSERT_FALSE(static_cast<bool>(refused)) << "the relay's refusal";
  EXPECT_NE(refused.error().message, ProviderRegistrations::kOrgRelayNotOurs);
  EXPECT_EQ(identity_->Get().value().backend_llm_api_key.Reveal(), "ppl1.old");

  gives = true;
  auto renewed = registrations_.RenewLlmKey();
  ASSERT_TRUE(static_cast<bool>(renewed)) << renewed.error().message;
  EXPECT_EQ(identity_->Get().value().backend_llm_api_key.Reveal(), "ppl1.new");
  server.Stop();
  relays_.CloseWorkflows(kOwner);
  relays_.CloseClients(kOwner);
}

TEST_F(ProviderRegistrationsTest, OurRelaysAreToldTheAccountIdOnlyOnceRegistered) {
  Ready();
  EXPECT_TRUE(registrations_.RegisteredAccountId().empty());
  RegisteredThere();
  EXPECT_EQ(registrations_.RegisteredAccountId(), identity_->Get().value().account_id);
  relays_.SetPorts(kOwner, {.registrations = &registrations_});
  EXPECT_EQ(relays_.RegisteredAccountId(), identity_->Get().value().account_id) << "what the push binding names";
}

TEST_F(ProviderRegistrationsTest, APreferredRegistrationLostAgainSoonIsMadeAgainAfterItsBackoff) {
  const int64_t now = 10'000'000;
  EXPECT_TRUE(registrations_.PreferredHealDue(kOwner, now)) << "the first loss: at once";
  const int64_t again = now + 1000;
  EXPECT_FALSE(registrations_.PreferredHealDue(kOwner, again)) << "lost again soon after: after the backoff";
  EXPECT_FALSE(registrations_.PreferredHealDue(kOwner, again + RegistrationLossBackoff::kFirstMs - 1));
  EXPECT_TRUE(registrations_.PreferredHealDue(kOwner, again + RegistrationLossBackoff::kFirstMs));
}

TEST_F(ProviderRegistrationsTest, OnlyARegistrationWeBelieveCurrentIsHealedAndThenAfterItsBackoff) {
  const auto lines = CapturedLines();
  Ready();
  const int64_t now = util::NowUnixMs();
  const int64_t mono = 5'000'000; // the backoff's clock (util::MonotonicNowMs)
  registrations_.HealPreferredRegistration(kOwner, now, mono);
  EXPECT_TRUE(lines->Text().empty()) << "not registered: nothing to make again";

  RegisteredThere();
  registrations_.HealPreferredRegistration(kOwner, now, mono);
  EXPECT_NE(lines->Text().find("the preferred relay no longer holds our registration; registering again"),
            std::string::npos);
  EXPECT_NE(lines->Text().find("registering again on the preferred relay failed: registration not configured"),
            std::string::npos);
  EXPECT_TRUE(identity_->Get().value().registered) << "a failed heal keeps what we hold";

  lines->Clear();
  registrations_.HealPreferredRegistration(kOwner, now - 24LL * 60 * 60 * 1000, mono + 1000);
  EXPECT_TRUE(lines->Text().empty()) << "lost again soon after: after the backoff (the wall clock set back: no matter)";
  registrations_.HealPreferredRegistration(kOwner, now, mono + 1000 + RegistrationLossBackoff::kFirstMs);
  EXPECT_NE(lines->Text().find("registering again"), std::string::npos) << "the backoff passed";
}

TEST_F(ProviderRegistrationsTest, ARelayNotOursSayingWeAreNotRegisteredHealsNothing) {
  const auto lines = CapturedLines();
  Ready();
  RegisteredThere();
  registrations_.Open(kOwner, *identity_, dir_.string());
  AsOurRelays().NotRegisteredAt("https://elsewhere.example"); // no relay of ours: not the preferred one
  EXPECT_TRUE(lines->Text().empty());
}

TEST_F(ProviderRegistrationsTest, APreferredChangeRenewsWhateverTheAutoRenewPreference) {
  Ready();
  RegisteredThere();
  Object card;
  card.set("card_version", int64_t{4});
  card.set("issued_at", int64_t{1'000});
  card_ = RegistrationPublishOpts{.account_card = card}; // a card newer than the one the relay took
  auto renewed = registrations_.RenewAtPreferred(kOwner);
  ASSERT_FALSE(static_cast<bool>(renewed)) << "it asked the preferred relay (none configured here)";
  EXPECT_EQ(renewed.error().message, "registration not configured");
}

TEST_F(ProviderRegistrationsTest, ThePreferredRegistrationAsAMyRelaysRecord) {
  Ready();
  auto record = registrations_.PreferredRegistrationRecord();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->state, RelayRegistrationRecord::State::NotRegistered);
  RegisteredThere();
  record = registrations_.PreferredRegistrationRecord();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->state, RelayRegistrationRecord::State::Registered);
  EXPECT_EQ(record->expires_at, "2099-01-01T00:00:00.000Z");
}

} // namespace
} // namespace pp::account
