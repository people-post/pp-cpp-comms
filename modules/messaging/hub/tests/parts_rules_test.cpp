// The rules our account, the people we know, our relays and the registrations keep for a page, on a whole hub: its
// profile, its vault and two relays of ours on this machine that note what they are asked. A reset revokes the account's
// registrations only from the account's one device (other relays first), and from any other takes this device's push
// binding away alone; the recovery phrase asks for the PIN though the app is unlocked; a contact's trust is stored in
// both of its forms; the push bindings follow a backend switch; a registration is stored for the account and the
// preferred relay of the moment it is stored. No AppRuntime until a test starts one: what is posted before does not run.
#include "messaging/hub/ConversationsHub.h"
#include "delivery/hub/OwnerKey.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "account/ContactLocator.h"
#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/runtime/AppRuntime.h"
#include "core/sockets/testing/ScriptedHttpServer.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/CryptoUtil.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/crypto/RecoveryPhrase.h"
#include "core/error/AppError.h"
#include "core/net/testing/TestRelayCertificates.h"
#include "core/people/ProfileIconCache.h"
#include "core/types/IPushDeviceRegistrar.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "messaging/testing/TestAccount.h"
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr const char kPin[] = "1234";
constexpr const char kExpires[] = "2099-01-01T00:00:00.000Z";

/** What our relays were asked, in the order it came: `preferred /v1/register/revoke r-preferred`. */
class Asked {
public:
  void Add(std::string line) {
    std::lock_guard lock(mu_);
    lines_.push_back(std::move(line));
  }
  /** What was asked since the last Take. */
  std::vector<std::string> Take() {
    std::lock_guard lock(mu_);
    return std::exchange(lines_, {});
  }

private:
  std::mutex mu_;
  std::vector<std::string> lines_;
};

using Lines = std::vector<std::string>;

/** A relay of ours on this machine: it takes our registration, our nickname and our push bindings, and notes each. */
class OurRelay {
public:
  OurRelay(std::string name, const uint8_t seed, Asked& asked) : name_(std::move(name)), relay_(seed), asked_(asked) {
    certificate_ = relay_.Certificate(1, {server_.Origin()}, static_cast<uint8_t>(seed + 1));
    server_.SetHandler([this](const core::test::ScriptedHttpServer::Request& request) { return Answer(request); });
  }
  ~OurRelay() { server_.Stop(); }
  OurRelay(const OurRelay&) = delete;
  OurRelay& operator=(const OurRelay&) = delete;

  std::string Origin() const { return server_.Origin(); }
  RelayId Id() const { return relay_.Id(); }
  const std::string& Certificate() const { return certificate_; }
  /** The account whose registration it answers for. */
  void SetAccount(std::string account_id) {
    std::lock_guard lock(mu_);
    account_id_ = std::move(account_id);
  }

private:
  core::test::ScriptedHttpServer::Reply Answer(const core::test::ScriptedHttpServer::Request& request) {
    const auto body = TryParseObject(request.body);
    const auto field = [&body](const char* key) {
      return body ? body->getString(key).value_or(std::string()) : std::string();
    };
    std::string line = name_ + " " + request.target;
    Object answer;
    answer.set("success", true);
    if (request.target == "/v1/register/start") {
      answer.set("challenge", std::string("c"));
    } else if (request.target == "/v1/register/finish") {
      line += " " + field("nickname");
      std::lock_guard lock(mu_);
      answer.set("account_id", account_id_);
      answer.set("registration_id", "r-" + name_);
      answer.set("expires_at", std::string(kExpires));
      answer.set("account_card_status", std::string("stored"));
      answer.set("kem_bound", true);
    } else if (request.target == "/v1/register/revoke") {
      line += " " + field("registration_id");
    } else if (request.target == "/v1/profile/nickname") {
      line += " " + field("nickname");
    } else if (request.target == "/v1/devices/register") {
      line += " " + field("device_id");
      answer.set("binding_id", "b-" + name_);
    } else if (request.target == "/v1/devices/unregister") {
      line += " " + field("binding_id");
    } else {
      return {.status = 404, .headers = {}, .body = "{}"}; // not noted: what a relay is asked beside these
    }
    asked_.Add(std::move(line));
    return {.status = 200, .headers = {}, .body = DumpJson(answer)};
  }

  std::string name_;
  core::test::TestRelay relay_;
  Asked& asked_;
  std::string certificate_;
  std::mutex mu_;
  std::string account_id_;
  core::test::ScriptedHttpServer server_;
};

/** A phone with a push token, for as long as it lives. */
class PhoneWithAToken final : public IPushDeviceRegistrar {
public:
  PhoneWithAToken() { SetInstance(this); }
  ~PhoneWithAToken() override { SetInstance(nullptr); }
  bool IsSupported() const override { return true; }
  Roe<std::string> GetPushToken() override { return std::string("token"); }
  std::string PlatformName() const override { return "android"; }
  std::string DeviceId() const override { return "phone"; }
};

class PartsRulesTest : public ::testing::Test {
protected:
  PartsRulesTest() : data_dir_(std::filesystem::temp_directory_path() / ("pp_parts_rules_" + util::GenerateUuid())) {}
  ~PartsRulesTest() override {
    hub_.Free();
    runtimes_.CloseProfile();
    profile_.reset();
    secrets_.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  /** The profile opens (locked), both relays ours: the preferred one from the build, the other from the config. */
  void Open() {
    std::filesystem::create_directories(data_dir_);
    ASSERT_TRUE(secrets_.Initialize(data_dir_.string()));
    hub_->BindSecrets(secrets_);
    auto opened = ProfileData::Open(
        {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex},
        data_dir_.string(), "");
    ASSERT_TRUE(opened) << opened.error().message;
    profile_ = std::move(*opened);
    runtimes_.OpenProfile(*profile_);
    HubSettings settings;
    settings.relay = {.base_url = preferred_.Origin(), .relay_id = preferred_.Id().ToString()};
    settings.registration = settings.relay;
    settings.relay_extra_base_urls = {other_.Origin()};
    settings.org_relay_certificate_b64 = preferred_.Certificate();
    settings.developer_relays = true;
    auto initialized = hub_->Initialize(settings, *profile_);
    ASSERT_TRUE(initialized) << initialized.error().message;
    ASSERT_TRUE(runtimes_.relays.Pins(kOwner)->Expect(other_.Origin(), other_.Id()));
    ASSERT_TRUE(runtimes_.relays.Pins(kOwner)->OfferCertificate(other_.Id(), other_.Certificate(), "a test"));
  }
  /** The PIN opens the vault and messaging comes up. */
  void Unlock() {
    ASSERT_TRUE(secrets_.Unlock(SecretText(kPin)));
    auto ready = hub_->EnsureMessagingReady();
    ASSERT_TRUE(ready) << ready.error().message;
    for (OurRelay* relay : {&preferred_, &other_}) {
      relay->SetAccount(Identity().account_id); // before anything registers: no AppRuntime runs yet
    }
  }
  /** Open, unlocked, and registered at both relays; what they were asked for it is taken. */
  void OpenRegistered() {
    ASSERT_NO_FATAL_FAILURE(Open());
    ASSERT_NO_FATAL_FAILURE(Unlock());
    auto registered = runtimes_.registrations.FinishAndPersistRegistration("Nick");
    ASSERT_TRUE(registered) << registered.error().message;
    runtimes_.registrations.OtherRelayRegistrations(kOwner)->RunDue(util::NowUnixMs());
    ASSERT_TRUE(runtimes_.registrations.RegisteredAt(other_.Origin()));
    (void)asked_.Take();
  }

  LocalIdentity Identity() { return profile_->identity->Get().value(); }
  /** Our account's card as another device of ours would send it: this device first, then that one. */
  void LinkAnotherDevice() {
    OwnCards& own = hub_->MeshMessaging().OwnAccountCards();
    const int64_t now = util::NowUnixMs();
    auto card = own.Card(now);
    ASSERT_TRUE(card) << card.error().message;
    card->devices.push_back(core::test::TestDevice::Make().Entry());
    card->issued_at += 1;
    auto signed_card =
        SignAccountCard(*card, [this](const ByteVector& bytes) { return profile_->identity->SignBytes(bytes); });
    ASSERT_TRUE(signed_card) << signed_card.error().message;
    auto learned = own.Learn(*signed_card, now + 1);
    ASSERT_TRUE(learned) << learned.error().message;
    ASSERT_EQ(learned->devices.size(), 2u);
  }
  /** A contact the address book knows by its Account ID, with a photo at `icon_url` ("": none). */
  Contact AddContact(const std::string& account_id, const std::string& icon_url = "") {
    core::DirectoryHit hit;
    hit.hit_id = account_id;
    hit.account_id = account_id;
    hit.nickname = "Bo";
    hit.ids = {{core::ContactIdKind::Account, account_id, true}};
    if (!icon_url.empty()) {
      hit.icon = core::ProfileIconRef{icon_url, "blob-1", ""};
    }
    auto added = profile_->contacts->AddFromDirectoryHit(hit);
    EXPECT_TRUE(added) << added.error().message;
    return *added;
  }

  std::filesystem::path data_dir_;
  Asked asked_;
  OurRelay preferred_{"preferred", 11, asked_};
  OurRelay other_{"other", 21, asked_};
  ProfileSecretsEngine secrets_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
};

// --- Our account ------------------------------------------------------------------------------

TEST_F(PartsRulesTest, AResetOnTheAccountsOneDeviceRevokesAtOurOtherRelaysThenAtThePreferredOne) {
  const PhoneWithAToken phone;
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  auto left = runtimes_.own_account.LeaveRelaysOnReset();
  ASSERT_TRUE(left) << left.error().message;
  EXPECT_EQ(asked_.Take(), (Lines{"other /v1/register/revoke r-other", "preferred /v1/register/revoke r-preferred"}));
}

TEST_F(PartsRulesTest, AResetWhileTheAccountHasAnotherDeviceRevokesNothingAndTakesThisDevicesBindingsAway) {
  const PhoneWithAToken phone;
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  ASSERT_TRUE(runtimes_.relays.SyncPushDevices());
  (void)asked_.Take();
  ASSERT_NO_FATAL_FAILURE(LinkAnotherDevice());
  auto left = runtimes_.own_account.LeaveRelaysOnReset();
  ASSERT_TRUE(left) << left.error().message;
  EXPECT_EQ(asked_.Take(),
            (Lines{"other /v1/devices/unregister b-other", "preferred /v1/devices/unregister b-preferred"}));
}

TEST_F(PartsRulesTest, ANewDeviceOfOursIsToldAsAKeptCardThatChanged) {
  ASSERT_NO_FATAL_FAILURE(OpenRegistered()); // done before the workers run: none of them signs a newer card of ours
  AppRuntime::Initialize(AppRuntimeConfig{});
  std::mutex mu;
  std::vector<std::string> told;
  std::vector<size_t> devices_kept;
  hub_->SetOnKeptCardChanged([&](const std::string& account) {
    auto kept = profile_->peer_cards->Get(account);
    std::lock_guard lock(mu);
    told.push_back(account);
    devices_kept.push_back(kept && *kept ? (*kept)->devices.size() : 0);
  });

  ASSERT_NO_FATAL_FAILURE(LinkAnotherDevice());

  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  hub_->SetOnKeptCardChanged(nullptr);
  // Once for the card that brought the device, again when this device signed the list anew.
  ASSERT_FALSE(told.empty());
  EXPECT_EQ(told, std::vector<std::string>(told.size(), Identity().account_id));
  EXPECT_EQ(devices_kept, std::vector<size_t>(told.size(), 2)) << "the device is kept by the time it is told";
  hub_->Shutdown();
  AppRuntime::Shutdown();
}

TEST_F(PartsRulesTest, AResetBeforeMessagingIsUpRevokesNothing) {
  const PhoneWithAToken phone;
  ASSERT_NO_FATAL_FAILURE(Open());
  auto left = runtimes_.own_account.LeaveRelaysOnReset(); // the devices are not known yet: this may not be the only one
  ASSERT_FALSE(left);
  EXPECT_EQ(left.error().message, "Messaging is not ready");
  EXPECT_EQ(asked_.Take(), Lines{});
}

TEST_F(PartsRulesTest, AClosedProfileAndOneThatFailedToOpenGiveNoIdentityToReadAndNothingIsRevoked) {
  const PhoneWithAToken phone;
  const auto ask = [this]() {
    (void)runtimes_.own_account.LeaveRelaysOnReset();
    EXPECT_FALSE(runtimes_.own_account.HasRecoveryPhrase());
    auto phrase = runtimes_.own_account.RecoveryPhrase(SecretText(kPin));
    ASSERT_FALSE(phrase);
    EXPECT_EQ(phrase.error().message, "Messaging is not ready");
    EXPECT_FALSE(runtimes_.own_account.ExportAccountCopy());
    EXPECT_EQ(asked_.Take(), Lines{});
  };
  /** Asks at each step of the way down, and refuses the profile when told to. */
  class Asking : public HubLifecycleListener {
  public:
    explicit Asking(std::function<void()> ask) : ask_(std::move(ask)) {}
    Roe<void> OnStoresOpened() override { return refuse ? Roe<void>(Error("refused")) : Roe<void>(); }
    void OnShutdown() override { ask_(); }
    bool refuse = false;

  private:
    std::function<void()> ask_;
  };
  Asking session([this]() {
    // Our card and our relays' registrations went first: this device's bindings alone, with nothing revoked.
    (void)runtimes_.own_account.LeaveRelaysOnReset();
    for (const std::string& line : asked_.Take()) {
      EXPECT_EQ(line.find("revoke"), std::string::npos) << line;
    }
    EXPECT_FALSE(runtimes_.own_account.ExportAccountCopy()) << "the locker went before the identity";
  });
  hub_->SetLifecycleListener(&session);
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  hub_->Shutdown();
  ask();
  session.refuse = true;
  HubSettings settings;
  settings.relay.base_url = preferred_.Origin();
  ASSERT_FALSE(hub_->Initialize(settings, *profile_));
  ask();
  hub_->SetLifecycleListener(nullptr);
}

TEST_F(PartsRulesTest, TheRecoveryPhraseIsGivenForThePinAloneThoughTheAppIsUnlocked) {
  auto closed = runtimes_.own_account.RecoveryPhrase(SecretText(kPin));
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.error().message, "Messaging is not ready");
  EXPECT_FALSE(runtimes_.own_account.HasRecoveryPhrase());

  ASSERT_NO_FATAL_FAILURE(Open());
  EXPECT_FALSE(runtimes_.own_account.HasRecoveryPhrase()) << "locked: not read";
  ASSERT_NO_FATAL_FAILURE(Unlock());
  EXPECT_TRUE(runtimes_.own_account.HasRecoveryPhrase());
  auto wrong = runtimes_.own_account.RecoveryPhrase(SecretText("4321"));
  ASSERT_FALSE(wrong) << "unlocked, and still the PIN is asked";
  EXPECT_EQ(AppError::CategoryOf(wrong.error()), ErrorCategory::Pin) << wrong.error().message;
  auto phrase = runtimes_.own_account.RecoveryPhrase(SecretText(kPin));
  ASSERT_TRUE(phrase) << phrase.error().message;
  ASSERT_TRUE(phrase->has_value());
  auto expected = EncodeRecoveryPhrase(profile_->identity->RecoverySeed().value().value());
  ASSERT_TRUE(expected);
  EXPECT_EQ((*phrase)->Reveal(), expected->Reveal());
  secrets_.Lock();
  EXPECT_FALSE(runtimes_.own_account.HasRecoveryPhrase()) << "locked again";
}

TEST_F(PartsRulesTest, AnAccountWithoutARecoverySeedHasNoPhraseAndThatIsNoError) {
  ASSERT_NO_FATAL_FAILURE(Open());
  ASSERT_NO_FATAL_FAILURE(Unlock());
  ASSERT_TRUE(profile_->identity->Modify([](LocalIdentity& ours) {
    ours.recovery_seed_b64.clear();
    return true;
  }));
  EXPECT_FALSE(runtimes_.own_account.HasRecoveryPhrase());
  auto wrong = runtimes_.own_account.RecoveryPhrase(SecretText("4321"));
  EXPECT_FALSE(wrong) << "the PIN comes first";
  auto none = runtimes_.own_account.RecoveryPhrase(SecretText(kPin));
  ASSERT_TRUE(none) << none.error().message;
  EXPECT_FALSE(none->has_value());
}

TEST_F(PartsRulesTest, AnAccountCopyIsGivenOnlyWithMessagingUp) {
  auto closed = runtimes_.own_account.ExportAccountCopy();
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.error().message, "Messaging is not ready");
  ASSERT_NO_FATAL_FAILURE(Open());
  ASSERT_NE(runtimes_.own_account.Locker(kOwner), nullptr) << "the locker is there before messaging is up";
  auto locked = runtimes_.own_account.ExportAccountCopy();
  ASSERT_FALSE(locked);
  EXPECT_EQ(locked.error().message, "Messaging is not ready");
  ASSERT_NO_FATAL_FAILURE(Unlock());
  ASSERT_TRUE(
      runtimes_.registrations.FinishAndPersistRegistration("Nick")); // a copy says where the account is registered
  auto copy = runtimes_.own_account.ExportAccountCopy();
  ASSERT_TRUE(copy) << copy.error().message;
  EXPECT_TRUE(TryParseObject(*copy).has_value());
}

// --- The people we know ------------------------------------------------------------------------

TEST_F(PartsRulesTest, AContactsTrustIsStoredInBothItsForms) {
  ASSERT_NO_FATAL_FAILURE(Open());
  ASSERT_NO_FATAL_FAILURE(Unlock());
  auto unknown = runtimes_.known_people.SetContactTrust("nobody", TrustLevel::Blocked);
  ASSERT_FALSE(unknown);
  EXPECT_EQ(unknown.error().message, "Contact not found");
  const Contact bo = AddContact(core::test::TestAccount::Make().account_id);
  for (const TrustLevel level : {TrustLevel::Blocked, TrustLevel::Friendly}) {
    ASSERT_TRUE(runtimes_.known_people.SetContactTrust(bo.id, level));
    const Contact stored = profile_->contacts->Get(bo.id).value().value();
    EXPECT_EQ(stored.local.trust, level);
    EXPECT_EQ(stored.trust, level) << "the mirror messaging reads";
    EXPECT_EQ(stored.server_nickname, bo.server_nickname) << "nothing else changed";
  }
}

TEST_F(PartsRulesTest, AContactIsAddedFromItsLocatorOnceTheProfileIsOpen) {
  const std::string account_id = core::test::TestAccount::Make().account_id;
  const std::string text = "Bo's: " + ContactCardText({.account_id = account_id, .nickname = "Bo"}).value();
  std::vector<Roe<ContactCardExchange::LocatorAdded>> answers;
  const auto done = [&answers](Roe<ContactCardExchange::LocatorAdded> added) { answers.push_back(std::move(added)); };
  runtimes_.known_people.AddContactFromLocator(text, done);
  ASSERT_EQ(answers.size(), 1u);
  ASSERT_FALSE(answers[0]);
  EXPECT_EQ(answers[0].error().message, "Messaging not ready");

  ASSERT_NO_FATAL_FAILURE(Open());
  runtimes_.known_people.AddContactFromLocator("no card in this", done);
  ASSERT_EQ(answers.size(), 2u);
  ASSERT_FALSE(answers[1]);
  EXPECT_EQ(answers[1].error().message, FindContactLocator("no card in this").error().message);

  runtimes_.known_people.AddContactFromLocator(text, done);
  auto kept = profile_->contacts->FindByIdentity(account_id, core::ContactIdKind::Account);
  ASSERT_TRUE(kept);
  ASSERT_TRUE(kept->has_value()) << "found in the text and added, whether its card is there yet or not";
  EXPECT_EQ((*kept)->server_nickname, "Bo");
}

TEST_F(PartsRulesTest, AContactsMissingCardIsAskedForAndOneNotThereAnswersNo) {
  std::vector<bool> answers;
  const auto done = [&answers](const bool kept) { answers.push_back(kept); };
  runtimes_.known_people.RefreshContactCard("nobody", done);
  EXPECT_EQ(answers, std::vector<bool>{false}) << "no profile open";
  ASSERT_NO_FATAL_FAILURE(Open());
  runtimes_.known_people.RefreshContactCard("nobody", done);
  EXPECT_EQ(answers, (std::vector<bool>{false, false}));

  const core::test::TestAccount account = core::test::TestAccount::Make();
  const Contact bo = AddContact(account.account_id);
  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(account.Card(), "directory"));
  runtimes_.known_people.RefreshContactCard(bo.id, done);
  EXPECT_EQ(answers, (std::vector<bool>{false, false, false})) << "its card is kept already: nothing asked";
}

TEST_F(PartsRulesTest, AContactsPhotoIsAskedForAndItsPathGivenOnceItIsHere) {
  std::vector<std::string> asked;
  std::vector<std::function<void()>> background;
  runtimes_.known_people.SetRunner(
      kOwner, {.running = []() { return true; },
               .post_background = [&background](std::function<void()> task) { background.push_back(std::move(task)); },
               .post_ui = [](std::function<void()>) {},
               .fetch_icon = [&asked](const std::string& dir, const std::string& key,
                                      const core::ProfileIconRef& icon) -> Roe<void> {
                 asked.push_back(icon.url);
                 return SaveProfileIconCache(dir, {1, 2, 3}, "png", {.url = icon.url, .blob_id = icon.blob_id}, key);
               }});
  ASSERT_NO_FATAL_FAILURE(Open());
  EXPECT_EQ(runtimes_.known_people.ContactIconPath(""), "");
  EXPECT_EQ(runtimes_.known_people.ContactIconPath("nobody"), "");
  const Contact plain = AddContact(core::test::TestAccount::Make().account_id);
  EXPECT_EQ(runtimes_.known_people.ContactIconPath(plain.id), "");
  EXPECT_TRUE(background.empty()) << "no photo named: nothing to fetch";

  const std::string url = "https://cdn.example/avatars/bo.png";
  const Contact bo = AddContact(core::test::TestAccount::Make().account_id, url);
  EXPECT_EQ(runtimes_.known_people.ContactIconPath(bo.id), "") << "not here yet";
  ASSERT_EQ(background.size(), 1u);
  background[0]();
  EXPECT_EQ(asked, std::vector<std::string>{url});
  const std::string path = runtimes_.known_people.ContactIconPath(bo.id);
  EXPECT_FALSE(path.empty());
  EXPECT_TRUE(std::filesystem::exists(path)) << path;
}

// --- Our relays: this device's push bindings ------------------------------------------------------

TEST_F(PartsRulesTest, ThisDevicesPushIsBoundAtEveryRelayThatHoldsOurRegistration) {
  const PhoneWithAToken phone;
  ASSERT_NO_FATAL_FAILURE(Open());
  EXPECT_TRUE(runtimes_.relays.SyncPushDevices()) << "messaging not up: nothing to bind yet, no error";
  ASSERT_NO_FATAL_FAILURE(Unlock());
  auto unregistered = runtimes_.relays.SyncPushDevices();
  ASSERT_FALSE(unregistered);
  EXPECT_EQ(unregistered.error().message, "Account not registered on the relay");
  EXPECT_EQ(asked_.Take(), Lines{});

  ASSERT_TRUE(runtimes_.registrations.FinishAndPersistRegistration("Nick"));
  (void)asked_.Take();
  ASSERT_TRUE(runtimes_.relays.SyncPushDevices());
  EXPECT_EQ(asked_.Take(), Lines{"preferred /v1/devices/register phone"}) << "not registered at the other one";
  runtimes_.registrations.OtherRelayRegistrations(kOwner)->RunDue(util::NowUnixMs());
  (void)asked_.Take();
  ASSERT_TRUE(runtimes_.relays.SyncPushDevices());
  EXPECT_EQ(asked_.Take(), (Lines{"other /v1/devices/register phone", "preferred /v1/devices/register phone"}));
}

TEST_F(PartsRulesTest, ABackendSwitchTakesThePushBindingsAwayAndUndoingItBindsThemAgain) {
  const PhoneWithAToken phone;
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  AppRuntime::Initialize(AppRuntimeConfig{});
  ASSERT_TRUE(runtimes_.relays.SyncPushDevices());
  (void)asked_.Take();

  runtimes_.relays.SetBackendSwitchPending(true);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(asked_.Take(),
            (Lines{"other /v1/devices/unregister b-other", "preferred /v1/devices/unregister b-preferred"}));
  EXPECT_TRUE(runtimes_.relays.SyncPushDevices());
  EXPECT_EQ(asked_.Take(), Lines{}) << "held off while the switch waits";

  runtimes_.relays.SetBackendSwitchPending(false);
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(asked_.Take(), (Lines{"other /v1/devices/register phone", "preferred /v1/devices/register phone"}));
  hub_->Shutdown();
  AppRuntime::Shutdown();
}

// --- The account's registrations ---------------------------------------------------------------------

TEST_F(PartsRulesTest, ARegistrationIsStoredWithOurCard) {
  ASSERT_NO_FATAL_FAILURE(Open());
  ASSERT_NO_FATAL_FAILURE(Unlock());
  auto registered = runtimes_.registrations.FinishAndPersistRegistration("Nick");
  ASSERT_TRUE(registered) << registered.error().message;
  const LocalIdentity ours = Identity();
  EXPECT_TRUE(ours.registered);
  EXPECT_EQ(ours.registration_id, "r-preferred");
  EXPECT_EQ(ours.registration_expires_at, kExpires);
  EXPECT_GT(ours.registered_card_issued_at, 0) << "our card went with it";
  EXPECT_EQ(asked_.Take(), (Lines{"preferred /v1/register/start", "preferred /v1/register/finish Nick"}));
}

TEST_F(PartsRulesTest, OurOtherRelaysFollowARegistrationAtThePreferredOne) {
  ASSERT_NO_FATAL_FAILURE(OpenRegistered()); // our card is out: nothing else sends us there again
  AppRuntime::Initialize(AppRuntimeConfig{});
  runtimes_.registrations.OtherRelayRegistrations(kOwner)->MakeDue(other_.Origin());
  ASSERT_TRUE(runtimes_.registrations.FinishAndPersistRegistration("Nick"));
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_TRUE(runtimes_.registrations.RegisteredAt(other_.Origin()));
  EXPECT_EQ(asked_.Take(), (Lines{"preferred /v1/register/start", "preferred /v1/register/finish Nick",
                                  "other /v1/register/start", "other /v1/register/finish " + Identity().nickname}));
  hub_->Shutdown();
  AppRuntime::Shutdown();
}

TEST_F(PartsRulesTest, ARenewalsAnswerIsStoredOnlyForTheAccountAndThePreferredRelayOfNow) {
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  const std::string account_id = Identity().account_id;
  RegistrationResult result;
  result.success = true;
  result.account_id = account_id;
  result.registration_id = "r-renewed";
  result.registered_backend_url = preferred_.Origin();
  EXPECT_FALSE(runtimes_.registrations.PersistRegistrationRenewal(result, "account:another"));
  EXPECT_FALSE(runtimes_.registrations.PersistRegistrationRenewal(result, ""));
  result.registered_backend_url = other_.Origin(); // made where the preferred relay was before it changed
  EXPECT_FALSE(runtimes_.registrations.PersistRegistrationRenewal(result, account_id));
  EXPECT_EQ(Identity().registration_id, "r-preferred") << "nothing stored";
  result.registered_backend_url = preferred_.Origin();
  auto stored = runtimes_.registrations.PersistRegistrationRenewal(result, account_id);
  ASSERT_TRUE(stored) << stored.error().message;
  EXPECT_EQ(Identity().registration_id, "r-renewed");
}

TEST_F(PartsRulesTest, ARenewalIsAskedOnlyWhenOneIsDueAndStoresNothingItself) {
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  EXPECT_EQ(runtimes_.registrations.RegistrationBackendUrl(), preferred_.Origin());
  auto none = runtimes_.registrations.MaybeAutoRenewRegistrationNetworkOnly(true);
  ASSERT_TRUE(none) << none.error().message;
  EXPECT_FALSE(none->has_value()) << "current, with our newest card: nothing due";
  EXPECT_EQ(asked_.Take(), Lines{});

  ASSERT_TRUE(profile_->identity->Modify([](LocalIdentity& ours) {
    ours.registration_expires_at = "2020-01-01T00:00:00.000Z";
    ours.registration_id = "r-old";
    return true;
  }));
  auto off = runtimes_.registrations.MaybeAutoRenewRegistrationNetworkOnly(false);
  ASSERT_TRUE(off);
  EXPECT_FALSE(off->has_value()) << "the person turned renewing off";
  auto due = runtimes_.registrations.MaybeAutoRenewRegistrationNetworkOnly(true);
  ASSERT_TRUE(due) << due.error().message;
  ASSERT_TRUE(due->has_value());
  EXPECT_EQ((*due)->registration_id, "r-preferred");
  EXPECT_EQ((*due)->account_card_issued_at, Identity().registered_card_issued_at) << "our card went with it";
  EXPECT_EQ(Identity().registration_id, "r-old") << "stored by PersistRegistrationRenewal, on the UI thread";
}

TEST_F(PartsRulesTest, ANewNicknameGoesToThePreferredRelay) {
  ASSERT_NO_FATAL_FAILURE(OpenRegistered());
  auto updated = runtimes_.registrations.UpdateRegisteredNickname("Nicky");
  ASSERT_TRUE(updated) << updated.error().message;
  EXPECT_EQ(asked_.Take(), Lines{"preferred /v1/profile/nickname Nicky"});
}

} // namespace
} // namespace pp::messaging
