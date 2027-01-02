#include "messaging/hub/ConversationsFacade.h"
#include "delivery/hub/OwnerKey.h"
#include "pricing/testing/FirstContactRows.h"
#include "messaging/hub/ConversationsHub.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "core/directory/DirectoryCodecs.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/crypto/TypedBlob.h"
#include "core/payment/PaymentPromiseCodec.h"
#include "pricing/PaymentPromiseWireCodec.h"
#include "pricing/PricingControlFamilies.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "messaging/testing/TestAccount.h"
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

ProfileStorage InMemoryStorage() {
  return {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex};
}

/** What the hub's listener (the session's stand-in) saw of the hub's borrowed stores at each step of the way down. */
class SeeingListener : public HubLifecycleListener {
public:
  explicit SeeingListener(ConversationsHub& hub) : hub_(hub) {}

  Roe<void> OnStoresOpened() override {
    if (refuse) {
      return Error("refused");
    }
    return {};
  }
  void OnGroupRosterChanged(const GroupRosterChange&) override { ++roster_changes; }
  void OnShutdown() override {
    rosters_at_shutdown = hub_.GroupRosterOrNull();
    content_at_shutdown = hub_.Content() != nullptr;
    peer_sessions_at_shutdown = hub_.PeerSessions();
  }

  bool refuse = false;
  int roster_changes = 0;
  IGroupRosterStore* rosters_at_shutdown = nullptr;
  bool content_at_shutdown = true;
  IPeerSessionStore* peer_sessions_at_shutdown = nullptr;

private:
  ConversationsHub& hub_;
};

/**
 * A hub on an in-memory profile in a temp folder of its own (no backend: no clients reach out), on runtimes the test
 * holds as the app's profile session does.
 */
class HubProfileLifetimeTest : public ::testing::Test {
protected:
  HubProfileLifetimeTest()
      : data_dir_(std::filesystem::temp_directory_path() / ("pp_hub_profile_" + util::GenerateUuid())) {}
  ~HubProfileLifetimeTest() override {
    // The hub goes before the runtimes and the profile it borrowed (the session closes them after the hub's Shutdown).
    hub_.Free();
    runtimes_.CloseProfile();
    profile_.reset();
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  /** As the app's profile session opens: the profile, then the runtimes' profile part on it, then the hub on them. */
  Roe<void> Open() {
    auto opened = ProfileData::Open(InMemoryStorage(), data_dir_.string(), "");
    if (!opened) {
      return opened.error();
    }
    runtimes_.CloseProfile();
    profile_ = std::move(*opened);
    runtimes_.OpenProfile(*profile_);
    return hub_->Initialize(HubSettings{}, *profile_);
  }
  /** As the app's profile session closes: the hub's Shutdown, then the runtimes' profile part, then the profile. */
  void Close() {
    hub_->Shutdown();
    runtimes_.CloseProfile();
    profile_.reset();
  }

  std::filesystem::path data_dir_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
};

TEST_F(HubProfileLifetimeTest, TheHubBorrowsTheSessionsStoresAndFreesNoneOfThem) {
  ASSERT_TRUE(Open());
  EXPECT_EQ(&hub_->Store(), profile_->threads.get());
  EXPECT_EQ(&hub_->Contacts(), profile_->contacts.get());
  EXPECT_EQ(&hub_->Identity(), profile_->identity.get());
  EXPECT_EQ(hub_->PeerSessions(), profile_->peer_sessions.get());
  EXPECT_EQ(hub_->GroupRosterOrNull(), profile_->rosters.get());
  EXPECT_EQ(hub_->ThreadMentions(), profile_->thread_mentions.get());
  EXPECT_EQ(&hub_->ThreadPrefs(), profile_->thread_prefs.get());
  EXPECT_EQ(hub_->Content(), profile_->content);
  EXPECT_EQ(hub_->InitiationBilling(), profile_->initiation_billing.get());
  EXPECT_EQ(hub_->PaymentPromises(), profile_->payment_promises.get());
  EXPECT_EQ(hub_->ProfileId(), data_dir_.filename().string());
  EXPECT_EQ(hub_->ProfileDataDir(), data_dir_.string());
  EXPECT_EQ(hub_->BackendDataDir(), data_dir_.string()); // no backend: the profile's folder

  hub_->Shutdown();
  // The hub let go of every store of the profile; the session's are all still open, until it closes them.
  EXPECT_FALSE(hub_->IsInitialized());
  EXPECT_EQ(hub_->GroupRosterOrNull(), nullptr);
  EXPECT_EQ(hub_->Content(), nullptr);
  EXPECT_EQ(hub_->PeerSessions(), nullptr);
  EXPECT_EQ(hub_->ThreadMentions(), nullptr);
  EXPECT_NE(profile_->threads, nullptr);
  EXPECT_NE(profile_->rosters, nullptr);
  EXPECT_NE(profile_->contacts, nullptr);
  EXPECT_NE(profile_->identity, nullptr);
  EXPECT_NE(profile_->peer_cards, nullptr);
  EXPECT_NE(profile_->content, nullptr);
  EXPECT_NE(profile_->initiation_billing, nullptr);
}

// The composer's question before a first message: held only for a price of a pair not open yet, by the send's own rule. The
// answer books nothing.
TEST_F(HubProfileLifetimeTest, TheComposerIsHeldForThePriceASendWouldBeRefusedFor) {
  ConversationsFacade facade(*hub_);
  EXPECT_FALSE(facade.IsInitiationOutboundBlocked("account:bob")) << "no profile open: no book";
  ASSERT_TRUE(Open());
  EXPECT_FALSE(facade.IsInitiationOutboundBlocked(""));
  InitiationBillingStore& book = *profile_->initiation_billing;
  for (const auto& row : pricing::testing::FirstContactRows()) {
    SCOPED_TRACE(row.Text());
    book.SetCardFloors([&row](const std::string&) -> std::optional<InitiationCardFloor> {
      return row.card_floor ? std::optional<InitiationCardFloor>({.floor_minor = *row.card_floor}) : std::nullopt;
    });
    ASSERT_TRUE(book.Set("account:bob", row.kept.value_or(InitiationPeerBilling{})));
    const InitiationPeerBilling before = book.Get("account:bob");
    EXPECT_EQ(facade.IsInitiationOutboundBlocked("account:bob"), !row.open && row.asked > 0);
    const InitiationPeerBilling after = book.Get("account:bob");
    EXPECT_EQ(after.state, before.state);
    EXPECT_EQ(after.offer_minor, before.offer_minor);
  }
  book.SetCardFloors(nullptr);
  Close();
  EXPECT_FALSE(facade.IsInitiationOutboundBlocked("account:bob")) << "closed: no book";
}

// After an Initialize that failed the book is still lent and the identity is not: what is due needs the book alone.
TEST_F(HubProfileLifetimeTest, AFailedInitializeAnswersTheComposerFromTheBookAlone) {
  SeeingListener session(*hub_);
  session.refuse = true;
  hub_->SetLifecycleListener(&session);
  ASSERT_FALSE(Open());
  ASSERT_EQ(hub_->InitiationBilling(), profile_->initiation_billing.get()) << "still lent";
  ASSERT_TRUE(profile_->initiation_billing->SetFloor("account:bob", 7));
  ConversationsFacade facade(*hub_);
  EXPECT_TRUE(facade.IsInitiationOutboundBlocked("account:bob"));
  EXPECT_FALSE(facade.IsInitiationOutboundBlocked("account:carol"));
  hub_->SetLifecycleListener(nullptr);
}

TEST_F(HubProfileLifetimeTest, ShutdownLetsGoOfEveryStoreOfTheProfileThePricingStoresToo) {
  ASSERT_TRUE(Open());
  EXPECT_NE(hub_->InitiationBilling(), nullptr);
  EXPECT_NE(hub_->PaymentPromises(), nullptr);

  hub_->Shutdown();
  // The closed profile's pricing stores are not read after its teardown (a reset wipes its folder next).
  EXPECT_EQ(hub_->InitiationBilling(), nullptr);
  EXPECT_EQ(hub_->PaymentPromises(), nullptr);
}

TEST_F(HubProfileLifetimeTest, TheListenerSeesTheStoresGoInTheOrderTheyAlwaysDid) {
  SeeingListener session(*hub_);
  hub_->SetLifecycleListener(&session);
  ASSERT_TRUE(Open());
  hub_->Shutdown();
  hub_->SetLifecycleListener(nullptr);
  // The rosters and the content store were let go of before the participants' OnShutdown; the peer sessions after.
  EXPECT_EQ(session.rosters_at_shutdown, nullptr);
  EXPECT_FALSE(session.content_at_shutdown);
  EXPECT_EQ(session.peer_sessions_at_shutdown, profile_->peer_sessions.get());
}

TEST_F(HubProfileLifetimeTest, ARosterChangeAfterShutdownNoLongerReachesTheHub) {
  SeeingListener session(*hub_);
  hub_->SetLifecycleListener(&session);
  ASSERT_TRUE(Open());
  GroupMetadata metadata;
  metadata.group_id = "g1";
  ASSERT_TRUE(profile_->rosters->UpsertMetadata(metadata));
  EXPECT_EQ(session.roster_changes, 1); // through the hub's hook on the rosters
  hub_->Shutdown();
  // The rosters outlive the hub's Shutdown now (the session closes them): the hub took its hook off them.
  ASSERT_TRUE(profile_->rosters->UpsertMetadata(metadata));
  EXPECT_EQ(session.roster_changes, 1);
  hub_->SetLifecycleListener(nullptr);
}

// What a group's members missed (LateCopies) on the profile's store: a member who goes takes theirs along, and a card
// the profile keeps, whoever brought it, lets what waits for its account go — here, of a group that is no more.
TEST_F(HubProfileLifetimeTest, TheRosterAndTheKeptCardsReachWhatTheGroupsMembersMissed) {
  AppRuntime::Initialize(AppRuntimeConfig{});
  ASSERT_TRUE(Open());
  const test::TestAccount bo = test::TestAccount::Make();
  const test::TestAccount cy = test::TestAccount::Make();
  for (const auto* account : {&bo, &cy}) {
    ASSERT_TRUE(profile_->rosters->UpsertMember("g1", {.member_identity = account->account_id}));
    ThreadMessage message;
    message.id = "m1";
    message.timestamp = util::NowUnixMs();
    hub_->MeshMessaging().Late()->Missed("g1", account->account_id, message);
  }
  ASSERT_EQ(profile_->group_missed->ListMembers()->size(), 2u);
  ASSERT_TRUE(profile_->rosters->RemoveMember("g1", bo.account_id));
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_EQ(*profile_->group_missed->ListMembers(), (std::vector<std::string>{cy.account_id}));

  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(cy.Card(), "directory"));
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  EXPECT_TRUE(profile_->group_missed->ListMembers()->empty());

  hub_->Shutdown();
  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(bo.Card(), "directory")); // it reaches no messaging that is gone
  Close();
  AppRuntime::Shutdown();
}

/** The accounts a hub's SetOnKeptCardChanged named, in order; told on workers. */
class KeptCardChanges {
public:
  std::function<void(const std::string&)> Listener() {
    return [this](const std::string& account) {
      std::lock_guard lock(mutex_);
      accounts_.push_back(account);
    };
  }
  /** What was told since the last call, once the workers are done. */
  std::vector<std::string> Take() {
    EXPECT_TRUE(AppRuntime::DrainWorkersThenUI());
    std::lock_guard lock(mutex_);
    return std::exchange(accounts_, {});
  }

private:
  std::mutex mutex_;
  std::vector<std::string> accounts_;
};

TEST_F(HubProfileLifetimeTest, AKeptCardThatChangesIsToldToTheAppOnceAndOnlyWhileTheHubIsOpen) {
  AppRuntime::Initialize(AppRuntimeConfig{});
  using Told = std::vector<std::string>;
  const test::TestAccount bo = test::TestAccount::Make();
  const test::TestAccount cy = test::TestAccount::Make();
  const test::TestAccount di = test::TestAccount::Make();
  const AccountCard bos_devices = bo.DeviceCard();
  KeptCardChanges changes;
  hub_->SetOnKeptCardChanged(changes.Listener()); // before Initialize: heard from it on
  ASSERT_TRUE(Open());

  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(bo.Card(), "directory"));
  EXPECT_EQ(changes.Take(), Told{bo.account_id}) << "the first card for an account";
  ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bos_devices, util::NowUnixMs(), "envelope"));
  EXPECT_EQ(changes.Take(), Told{bo.account_id}) << "its devices, now known";
  ASSERT_TRUE(profile_->peer_cards->AddAccountCard(bos_devices, util::NowUnixMs(), "directory"));
  EXPECT_EQ(changes.Take(), Told{}) << "the same card, come another way";

  KeptCardChanges others;
  hub_->SetOnKeptCardChanged(others.Listener()); // set while open: it replaces the first
  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(cy.Card(), "directory"));
  EXPECT_EQ(others.Take(), Told{cy.account_id});
  EXPECT_EQ(changes.Take(), Told{});

  hub_->Shutdown();
  ASSERT_TRUE(
      profile_->peer_cards->AddKeyCard(di.Card(), "directory")); // the profile's cards outlive the hub's Shutdown
  EXPECT_EQ(others.Take(), Told{});
  Close();
  ASSERT_TRUE(Open());
  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(di.Card(), "directory"));
  EXPECT_EQ(others.Take(), Told{}) << "cleared by Shutdown: the app sets it again";
  Close();
  AppRuntime::Shutdown();
}

TEST_F(HubProfileLifetimeTest, ShutdownWaitsForAKeptCardsCallUnderWayAndDropsTheOneStillQueued) {
  AppRuntime::Initialize(AppRuntimeConfig{});
  const test::TestAccount bo = test::TestAccount::Make();
  const test::TestAccount cy = test::TestAccount::Make();
  std::binary_semaphore inside{0};
  std::atomic<bool> finished{false};
  std::atomic<bool> closed{false};
  std::atomic<int> calls{0};
  hub_->SetOnKeptCardChanged([&](const std::string&) {
    EXPECT_FALSE(closed) << "ran after Shutdown";
    if (calls++ > 0) {
      return;
    }
    inside.release();
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // Shutdown begins meanwhile
    finished = true;
  });
  ASSERT_TRUE(Open());
  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(bo.Card(), "directory"));
  EXPECT_TRUE(inside.try_acquire_for(std::chrono::minutes(1))) << "never told"; // not a race: a bound for a failure
  ASSERT_TRUE(profile_->peer_cards->AddKeyCard(cy.Card(), "directory"));        // told now or dropped, never after

  hub_->Shutdown();

  closed = true;
  EXPECT_TRUE(finished) << "Shutdown waited for the call under way";
  ASSERT_TRUE(AppRuntime::DrainWorkersThenUI());
  Close();
  AppRuntime::Shutdown();
}

TEST_F(HubProfileLifetimeTest, TheMessagingKnowsWhomWeHaveATieWith) {
  ASSERT_TRUE(Open());
  const test::TestAccount bo = test::TestAccount::Make();
  const test::TestAccount cy = test::TestAccount::Make();
  Contact contact;
  contact.id = "c1";
  contact.display_name = "Bo";
  contact.ids.push_back({.kind = core::ContactIdKind::Account, .value = bo.account_id});
  ASSERT_TRUE(profile_->contacts->Upsert(contact));
  EXPECT_TRUE(hub_->MeshMessaging().Tied(bo.account_id));
  EXPECT_FALSE(hub_->MeshMessaging().Tied(cy.account_id));
  Close();
}

// A worker's step with the groups (a call's catch-up, a guest's invite) against a sign-out: it runs only while the groups
// are open, and Shutdown waits for one under way before the workflow and the stores it reads go.
TEST_F(HubProfileLifetimeTest, AStepWithTheGroupsRunsOnlyWhileTheyAreOpenAndShutdownWaitsForIt) {
  EXPECT_FALSE(hub_->WithGroups([](GroupMembershipWorkflow&) {})) << "not open before Initialize";
  ASSERT_TRUE(Open());
  std::atomic<bool> inside{false};
  std::atomic<bool> finished{false};
  std::thread worker([&]() {
    EXPECT_TRUE(hub_->WithGroups([&](GroupMembershipWorkflow& groups) {
      inside = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(200)); // Shutdown begins meanwhile
      EXPECT_FALSE(groups.IsDissolved("g1"));                      // the workflow and its rosters are still there
      finished = true;
    }));
  });
  while (!inside) {
    std::this_thread::yield();
  }

  hub_->Shutdown();

  EXPECT_TRUE(finished) << "Shutdown waited for the step under way";
  worker.join();
  EXPECT_FALSE(hub_->WithGroups([](GroupMembershipWorkflow&) { ADD_FAILURE() << "ran after Shutdown"; }));
}

/** Asks for the app's shutdown while the local stack comes up, once: the bring-up is given up. */
class ShutdownMidBringUpListener : public HubLifecycleListener {
public:
  explicit ShutdownMidBringUpListener(ConversationsHub& hub) : hub_(hub) {}
  void OnLocalStackReady() override {
    if (std::exchange(ask_shutdown, false)) {
      hub_.RequestShutdown();
    }
  }
  void OnMessagingBuilt() override { ++built; }
  void OnMessagingDropped() override { ++dropped; }
  void StopMesh() override { ++mesh_stops; }
  bool ask_shutdown = true;
  int built = 0;
  int dropped = 0;
  int mesh_stops = 0;

private:
  ConversationsHub& hub_;
};

// A bring-up given up leaves messaging as Initialize built it, and only Shutdown frees it: after a teardown that was
// abandoned the next bring-up goes on with the same objects.
TEST_F(HubProfileLifetimeTest, ABringUpGivenUpLeavesMessagingToShutdown) {
  std::filesystem::create_directories(data_dir_);
  ProfileSecretsEngine secrets;
  ASSERT_TRUE(secrets.Initialize(data_dir_.string()));
  hub_->BindSecrets(secrets);
  ShutdownMidBringUpListener session(*hub_);
  hub_->SetLifecycleListener(&session);
  ASSERT_TRUE(Open());
  ASSERT_TRUE(secrets.Unlock(SecretText("1234")));
  ASSERT_TRUE(hub_->WithGroups([](GroupMembershipWorkflow&) {})) << "open from Initialize";
  const MeshDeliveryOrchestrator* const built = hub_->MeshMessagingOrNull();
  ASSERT_NE(built, nullptr);

  EXPECT_FALSE(hub_->EnsureMessagingReady()) << "the shutdown asked mid-way gives the bring-up up";
  EXPECT_FALSE(hub_->IsMessagingReady());
  EXPECT_EQ(hub_->MeshMessagingOrNull(), built);
  EXPECT_TRUE(hub_->WithGroups([](GroupMembershipWorkflow&) {})) << "the groups stay open";
  EXPECT_EQ(session.dropped, 0);
  EXPECT_EQ(session.mesh_stops, 0);

  hub_->CancelShutdownRequest(); // the teardown was abandoned
  auto ready = hub_->EnsureMessagingReady();
  ASSERT_TRUE(ready) << ready.error().message;
  EXPECT_TRUE(hub_->IsMessagingReady());
  EXPECT_EQ(hub_->MeshMessagingOrNull(), built);
  EXPECT_EQ(session.built, 1);

  Close();
  EXPECT_EQ(session.dropped, 1);
  EXPECT_EQ(session.mesh_stops, 1);
  hub_->SetLifecycleListener(nullptr);
  secrets.Shutdown();
}

/** Holds the bring-up where the local stack is ready, until the hub's shutdown was asked and a while longer. */
class HeldBringUpListener : public HubLifecycleListener {
public:
  explicit HeldBringUpListener(ConversationsHub& hub) : hub_(hub) {}
  void OnLocalStackReady() override {
    inside = true;
    while (!hub_.ShutdownRequested()) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // Shutdown goes on meanwhile
    left = true;
  }
  void OnMessagingDropped() override { dropped_after_it = left.load(); }
  std::atomic<bool> inside{false};
  std::atomic<bool> left{false};
  std::optional<bool> dropped_after_it;

private:
  ConversationsHub& hub_;
};

// Shutdown is called once the runtime has quiesced, so no bring-up is under way. One that is all the same, on a worker,
// ends before messaging goes, and leaves nothing built.
TEST_F(HubProfileLifetimeTest, ABringUpStillUnderWayEndsBeforeShutdownFreesMessaging) {
  std::filesystem::create_directories(data_dir_);
  ProfileSecretsEngine secrets;
  ASSERT_TRUE(secrets.Initialize(data_dir_.string()));
  hub_->BindSecrets(secrets);
  HeldBringUpListener session(*hub_);
  hub_->SetLifecycleListener(&session);
  ASSERT_TRUE(Open());
  ASSERT_TRUE(secrets.Unlock(SecretText("1234")));
  std::thread worker([&]() { EXPECT_FALSE(hub_->EnsureMessagingReady()); });
  while (!session.inside) {
    std::this_thread::yield();
  }

  hub_->Shutdown();

  EXPECT_EQ(session.dropped_after_it, true);
  EXPECT_EQ(hub_->MeshMessagingOrNull(), nullptr);
  EXPECT_FALSE(hub_->IsMessagingReady());
  worker.join();
  EXPECT_FALSE(hub_->EnsureMessagingReady()) << "nothing is built after Shutdown";
  EXPECT_EQ(hub_->MeshMessagingOrNull(), nullptr);
  hub_->SetLifecycleListener(nullptr);
  secrets.Shutdown();
}

TEST_F(HubProfileLifetimeTest, AFailedInitializeKeepsTheProfileBorrowedAsTheHubKeptItsStores) {
  SeeingListener session(*hub_);
  session.refuse = true;
  hub_->SetLifecycleListener(&session);
  auto opened = Open();
  ASSERT_FALSE(opened);
  EXPECT_EQ(opened.error().message, "refused");
  EXPECT_FALSE(hub_->IsInitialized());
  EXPECT_EQ(&hub_->Store(), profile_->threads.get());
  EXPECT_EQ(hub_->GroupRosterOrNull(), profile_->rosters.get());
  hub_->SetLifecycleListener(nullptr);
}

// A failed Initialize leaves nothing of the runtimes open on the profile's identity: the next opening frees the old
// profile (its identity with it) before Initialize opens them again, so what Initialize opened closes before the error,
// in Shutdown's order (My relays, the other relays' registrations, the clients and pins) and the identity is let go of.
TEST_F(HubProfileLifetimeTest, AFailedInitializeLeavesNothingOfTheRuntimesOpenOnTheProfilesIdentity) {
  SeeingListener session(*hub_);
  session.refuse = true;
  hub_->SetLifecycleListener(&session);
  ASSERT_FALSE(Open());
  // The profile stays open (the session's); its identity registered, as a profile that ran before.
  ASSERT_TRUE(profile_->identity->SetDek(ByteVector(kDataEncryptionKeySize, 7)));
  auto identity = profile_->identity->LoadOrCreate();
  ASSERT_TRUE(identity);
  LocalIdentity registered = *identity;
  registered.registered = true;
  ASSERT_TRUE(profile_->identity->Update(registered));

  EXPECT_EQ(runtimes_.relays.MyRelays(kOwner), nullptr) << "My relays closed";
  EXPECT_EQ(runtimes_.registrations.OtherRelayRegistrations(kOwner), nullptr)
      << "the other relays' registrations closed";
  EXPECT_EQ(runtimes_.relays.Pins(kOwner), nullptr) << "the clients and the pins closed";
  EXPECT_EQ(runtimes_.registrations.RegisteredAccountId(), "") << "no runtime reads the identity any more";
  EXPECT_EQ(runtimes_.relays.RegisteredAccountId(), "");
  hub_->SetLifecycleListener(nullptr);
}

// The session opens the profile again after a failed Initialize, freeing the one the hub still borrows first: the next
// Initialize reads none of the freed profile's stores (its address disclosure read the old address book).
TEST_F(HubProfileLifetimeTest, AnInitializeAfterAFailedOneReadsNothingOfTheFreedProfile) {
  SeeingListener session(*hub_);
  session.refuse = true;
  hub_->SetLifecycleListener(&session);
  ASSERT_FALSE(Open());
  Contact contact;
  contact.id = "c1";
  contact.display_name = "Ann";
  ASSERT_TRUE(profile_->contacts->Upsert(contact)); // an address book with someone in it, freed with the profile
  session.refuse = false;
  ASSERT_TRUE(Open()); // frees the old profile, then initializes on the new one
  EXPECT_TRUE(hub_->IsInitialized());
  EXPECT_EQ(&hub_->Contacts(), profile_->contacts.get());
  hub_->Shutdown();
  hub_->SetLifecycleListener(nullptr);
}

TEST_F(HubProfileLifetimeTest, AResetReinitializesTheSameHubOnAProfileOpenedAgain) {
  ASSERT_TRUE(Open());
  Close(); // the session closes the profile after the hub's Shutdown
  ASSERT_TRUE(Open());
  EXPECT_TRUE(hub_->IsInitialized());
  EXPECT_EQ(&hub_->Store(), profile_->threads.get());
  EXPECT_EQ(hub_->InitiationBilling(), profile_->initiation_billing.get());
  EXPECT_TRUE(hub_->PaymentPromises()->List());
  hub_->Shutdown();
}

/** What the listener saw of the session's runtimes, through the hub, at one step of the way down. */
struct RuntimesSeen {
  RelayAccess* relays = nullptr;
  SystemControlRegistry* system_controls = nullptr;
  PeerSigningKeyStore* signing_keys = nullptr;
  bool locker = false;
  size_t families = 0;
  bool resolver_open = false;
  bool shadows_open = false;
};

/** Notes the runtimes as the hub lends them at each step of its Shutdown (the hub's listener, the session's stand-in). */
class RuntimesListener : public HubLifecycleListener {
public:
  RuntimesListener(ConversationsHub& hub, SessionRuntimes& runtimes) : hub_(hub), runtimes_(runtimes) {}

  void OnTeardownStarting() override { teardown_starting = See(); }
  void OnMessagingDropped() override { messaging_dropped = See(); }
  void OnShutdown() override { shutdown = See(); }

  RuntimesSeen teardown_starting;
  RuntimesSeen messaging_dropped;
  RuntimesSeen shutdown;

private:
  RuntimesSeen See() {
    return {.relays = &hub_.Runtimes(kOwner).relays,
            .system_controls = &hub_.SystemControls(),
            .signing_keys = &hub_.SigningKeys(),
            .locker = hub_.Runtimes(kOwner).own_account.Locker(kOwner) != nullptr,
            .families = hub_.SystemControls().Snapshot()->size(),
            .resolver_open = runtimes_.account_keys != nullptr,
            .shadows_open = runtimes_.directory_shadows != nullptr};
  }

  ConversationsHub& hub_;
  SessionRuntimes& runtimes_;
};

PeerSigningKeyRecord AKey() {
  return {.signing_public_key_b64 = "key", .source = "test"};
}

TEST_F(HubProfileLifetimeTest, TheHubBorrowsTheSessionsRuntimesForItsWholeLife) {
  // From its construction: the session's objects, not copies.
  EXPECT_EQ(&hub_->Runtimes(kOwner).relays, &runtimes_.relays);
  EXPECT_EQ(&hub_->SystemControls(), &runtimes_.system_controls);
  EXPECT_EQ(&hub_->SigningKeys(), &runtimes_.signing_keys);
  EXPECT_EQ(runtimes_.account_keys, nullptr) << "no profile open: no resolver";

  ASSERT_TRUE(Open());
  // The profile part is the session's, opened before Initialize; the hub borrows it.
  ASSERT_NE(runtimes_.account_keys, nullptr);
  ASSERT_NE(runtimes_.directory_shadows, nullptr);
  EXPECT_EQ(&hub_->DirectoryShadows(), runtimes_.directory_shadows.get());
  EXPECT_EQ(&hub_->Runtimes(kOwner).relays, &runtimes_.relays);
  EXPECT_NE(hub_->Runtimes(kOwner).own_account.Locker(kOwner), nullptr);
  // The hub's families (and pricing's) are bound in the session's registry.
  EXPECT_TRUE(runtimes_.system_controls.Snapshot()->size() >= 2u);
  runtimes_.signing_keys.PutUncheckedForTest("account", "account:peer", AKey());

  hub_->Shutdown();
  // The hub let go of them; the session's runtimes, the profile part included, are all still there until it closes.
  EXPECT_EQ(&hub_->Runtimes(kOwner).relays, &runtimes_.relays);
  EXPECT_EQ(hub_->Runtimes(kOwner).own_account.Locker(kOwner), nullptr);
  EXPECT_TRUE(runtimes_.system_controls.Snapshot()->empty()) << "every family the hub bound is unbound";
  EXPECT_NE(runtimes_.account_keys, nullptr);
  EXPECT_NE(runtimes_.directory_shadows, nullptr);
  EXPECT_TRUE(runtimes_.signing_keys.Get("account", "account:peer"));

  runtimes_.CloseProfile();
  EXPECT_EQ(runtimes_.account_keys, nullptr);
  EXPECT_EQ(runtimes_.directory_shadows, nullptr);
  EXPECT_FALSE(runtimes_.signing_keys.Get("account", "account:peer")) << "the closed profile's keys are forgotten";
  profile_.reset();
}

TEST_F(HubProfileLifetimeTest, TheListenerSeesTheSameRuntimesAtEveryStepDown) {
  RuntimesListener session(*hub_, runtimes_);
  hub_->SetLifecycleListener(&session);
  ASSERT_TRUE(Open());
  hub_->Shutdown();
  hub_->SetLifecycleListener(nullptr);
  for (const RuntimesSeen* seen : {&session.teardown_starting, &session.messaging_dropped, &session.shutdown}) {
    EXPECT_EQ(seen->relays, &runtimes_.relays);
    EXPECT_EQ(seen->system_controls, &runtimes_.system_controls);
    EXPECT_EQ(seen->signing_keys, &runtimes_.signing_keys);
    // The session's profile part outlives every step of the hub's Shutdown.
    EXPECT_TRUE(seen->resolver_open);
    EXPECT_TRUE(seen->shadows_open);
  }
  // The close points stay where they were: the families and the locker go after messaging is dropped, before the
  // participants' OnShutdown.
  EXPECT_TRUE(session.teardown_starting.locker);
  EXPECT_TRUE(session.messaging_dropped.locker);
  EXPECT_FALSE(session.shutdown.locker);
  EXPECT_GT(session.messaging_dropped.families, 0u);
  EXPECT_EQ(session.messaging_dropped.families, session.teardown_starting.families);
  EXPECT_EQ(session.shutdown.families, 0u);
}

TEST_F(HubProfileLifetimeTest, AResetClosesTheRuntimesProfilePartAndOpensItAgainOnTheSameRuntimes) {
  ASSERT_TRUE(Open());
  const size_t families = runtimes_.system_controls.Snapshot()->size();
  runtimes_.signing_keys.PutUncheckedForTest("account", "account:peer", AKey());
  Close();
  EXPECT_EQ(runtimes_.account_keys, nullptr);
  EXPECT_FALSE(runtimes_.signing_keys.Get("account", "account:peer"));

  ASSERT_TRUE(Open());
  // The same runtimes, opened again for the new profile: the hub binds its families in the same registry again.
  EXPECT_TRUE(hub_->IsInitialized());
  EXPECT_EQ(&hub_->Runtimes(kOwner).relays, &runtimes_.relays);
  ASSERT_NE(runtimes_.directory_shadows, nullptr);
  EXPECT_EQ(&hub_->DirectoryShadows(), runtimes_.directory_shadows.get());
  EXPECT_EQ(runtimes_.system_controls.Snapshot()->size(), families);
  EXPECT_NE(hub_->Runtimes(kOwner).own_account.Locker(kOwner), nullptr);
  Close();
}

TEST_F(HubProfileLifetimeTest, TheHubsPortsComeOffTheRuntimesWhenItGoes) {
  ASSERT_TRUE(Open());
  Close();
  hub_.Free();
  // The runtimes outlive the hub: what they ask of it now answers no / nothing instead of reaching a freed hub.
  EXPECT_FALSE(runtimes_.relays.MessagingReady());
  EXPECT_EQ(runtimes_.relays.RegisteredAccountId(), "");
  EXPECT_EQ(runtimes_.registrations.RegisteredAccountId(), "");
  runtimes_.link_status.NewSession(); // its health port is the hub's: gone, nothing reset
  runtimes_.link_status.Stop();
}

TEST_F(HubProfileLifetimeTest, ThePaymentPromiseFamilyChecksSignaturesWithTheSessionsKeyResolver) {
  ASSERT_TRUE(Open());
  // We are the profile's account (its identity, unlocked); Bob's account key is known, as from his kept card.
  ASSERT_TRUE(profile_->identity->SetDek(ByteVector(kDataEncryptionKeySize, 7)));
  auto us = profile_->identity->LoadOrCreate();
  ASSERT_TRUE(us);
  const MlDsaKeyPair bob = *MlDsa::GenerateKeyPair();
  const std::string bob_id = "account:bob";
  auto bob_key = WriteTypedBlobB64(pp::crypto::BlobKind::kSignaturePublicKey, bob.public_key);
  ASSERT_TRUE(bob_key);
  runtimes_.signing_keys.PutUncheckedForTest(ContactIdKindToString(core::ContactIdKind::Account), bob_id,
                                             {.signing_public_key_b64 = *bob_key, .source = "test"});

  // Bob's signed offer to us, as it arrives in the chat stream.
  PaymentPromise promise;
  promise.promise_id = "promise:" + util::GenerateUuid();
  promise.payer_account_id = us->account_id;
  promise.payee_account_id = bob_id;
  promise.amount_minor = 100;
  promise.created_at_ms = 1700000000000;
  auto signature = PaymentPromiseCodec::SignPromise(bob.secret_key, promise);
  ASSERT_TRUE(signature);
  promise.payee_signature_b64 = *signature;
  auto message =
      PaymentPromiseWireCodec::BuildSystemMessage("t-1", PaymentPromiseControlType::PromiseOffer, promise, "x");
  ASSERT_TRUE(message);
  auto family = runtimes_.system_controls.Find(*message);
  ASSERT_TRUE(family);
  EXPECT_EQ(family->name, kPaymentPromiseFamily);

  // The family checks the signature with the session's key resolver (it was bound before the resolver existed and
  // refused every promise: "account signing keys unavailable").
  SystemControlContext from_bob;
  from_bob.sender_identity = bob_id;
  auto applied = family->apply(*message, from_bob);
  ASSERT_TRUE(applied) << applied.error().message;
  auto pending = hub_->PaymentPromises()->ListPendingInbound();
  ASSERT_TRUE(pending);
  EXPECT_EQ(pending->size(), 1u);
  Close();
}

// The status line (LinkStatus, any thread: the OS monitor's report) resets the orchestrator's relay health through its
// port. The port is bound to the orchestrator while it lives and taken off (under the status line's lock, which a
// report in progress holds) before it goes: it never reads the hub's orchestrator pointer from another thread.
TEST_F(HubProfileLifetimeTest, TheStatusLinesHealthPortIsBoundToTheOrchestratorOnlyWhileItLives) {
  EXPECT_FALSE(runtimes_.link_status.RelayHealthBound()) << "no messaging yet";
  ASSERT_TRUE(Open());
  EXPECT_TRUE(runtimes_.link_status.RelayHealthBound());
  runtimes_.link_status.NewSession(); // resets the orchestrator's copy through the port
  EXPECT_EQ(hub_->MeshMessaging().RelayPoll(), MeshDeliveryOrchestrator::RelayPollState::Unknown);
  hub_->Shutdown();
  EXPECT_FALSE(runtimes_.link_status.RelayHealthBound()) << "taken off before the orchestrator went";
  runtimes_.link_status.NewSession(); // reaches nothing
  runtimes_.link_status.Stop();
  runtimes_.CloseProfile();
  profile_.reset();
}

// The same under load: the OS network flaps on another thread while the profile opens and closes (messaging built and
// dropped each time). Before, the port read the hub's orchestrator pointer unlocked while the hub's thread reset it.
TEST_F(HubProfileLifetimeTest, NetworkReportsOnAnotherThreadWhileMessagingIsBuiltAndDropped) {
  std::atomic<bool> stop{false};
  std::thread monitor([this, &stop]() {
    bool linked = false;
    while (!stop.load()) {
      runtimes_.link_status.OnNetwork(linked); // an outage resets the relay health through the port
      linked = !linked;
    }
  });
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(Open());
    Close();
  }
  stop.store(true);
  monitor.join();
  runtimes_.link_status.Stop();
  EXPECT_FALSE(runtimes_.link_status.RelayHealthBound());
}

// The relay signer (our relays' clients sign each request with the profile's identity, from any thread) is safe on its
// own: once the identity is gone (Shutdown, then the session frees the profile) a client still holding the signer gets
// the signer's error, whatever the teardown quiesce did, instead of reaching a null or freed identity.
TEST_F(HubProfileLifetimeTest, TheRelaySignerFailsCleanlyOnceTheIdentityIsGone) {
  std::filesystem::create_directories(data_dir_);
  ProfileSecretsEngine secrets;
  ASSERT_TRUE(secrets.Initialize(data_dir_.string()));
  hub_->BindSecrets(secrets);
  ASSERT_TRUE(Open());
  ASSERT_TRUE(secrets.Unlock(SecretText("1234"))); // a new vault: its key goes to the profile's stores
  auto ready = hub_->EnsureMessagingReady();       // the signer is wired with the local messaging stack
  ASSERT_TRUE(ready) << ready.error().message;
  const RelayAuthSigner signer = runtimes_.relays.Clients(kOwner).Signer(); // what a client in flight holds
  const std::vector<uint8_t> request{1, 2, 3};
  EXPECT_TRUE(signer(request)) << "signs while the profile is open";

  Close(); // the hub's Shutdown, then the profile (and its identity) freed
  auto after = signer(request);
  ASSERT_FALSE(after);
  EXPECT_EQ(after.error().message, "Relay auth signer not configured");
  secrets.Shutdown();
}

TEST(HubAloneTest, AHubBuiltAloneOwnsItsRuntimesAndOpensTheirProfilePartItself) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("pp_hub_alone_" + util::GenerateUuid());
  auto opened = ProfileData::Open(InMemoryStorage(), dir.string(), "");
  ASSERT_TRUE(opened);
  std::unique_ptr<ProfileData> profile = std::move(*opened);
  {
    test::TestOwner<ConversationsHub> hub;
    ASSERT_TRUE(hub->Initialize(HubSettings{}, *profile));
    EXPECT_NE(hub->Runtimes(kOwner).own_account.Locker(kOwner), nullptr);
    hub->DirectoryShadows().Clear(); // its own runtimes' profile part, opened at Initialize
    hub->SigningKeys().PutUncheckedForTest("account", "account:peer", AKey());
    hub->Shutdown();
    EXPECT_FALSE(hub->SigningKeys().Get("account", "account:peer")) << "closed at Shutdown, as the session closes it";
    ASSERT_TRUE(hub->Initialize(HubSettings{}, *profile));
    EXPECT_TRUE(hub->IsInitialized());
  } // the hub shuts down and goes before the profile it borrowed
  profile.reset();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(ProfileDataTest, OpenRefusesWithoutStorage) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("pp_profile_" + util::GenerateUuid());
  auto opened = ProfileData::Open(ProfileStorage{}, dir.string(), "");
  ASSERT_FALSE(opened);
  EXPECT_EQ(opened.error().message, "No storage for the profile's stores");
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(ProfileDataTest, ABackendGivesTheIdentityItsFolder) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("pp_profile_" + util::GenerateUuid());
  auto opened = ProfileData::Open(InMemoryStorage(), dir.string(), "prod");
  ASSERT_TRUE(opened);
  EXPECT_TRUE(std::filesystem::is_directory(dir));
  EXPECT_EQ((*opened)->profile_id, dir.filename().string());
  EXPECT_EQ((*opened)->backend_data_dir, (dir / "backends" / "prod").string());
  opened->reset();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

/** Stores that note when they go, to see the order a profile closes in. */
std::vector<std::string>* g_closed = nullptr;

template <typename Store>
class Noted : public Store {
public:
  template <typename... Args>
  explicit Noted(std::string name, Args&&... args) : Store(std::forward<Args>(args)...), name_(std::move(name)) {}
  ~Noted() override { g_closed->push_back(name_); }

private:
  std::string name_;
};

Roe<ProfileStores> OpenNotedStores(const std::string&, const std::string&) {
  ProfileStores stores;
  auto threads = std::make_unique<Noted<InMemoryConversationStore>>("threads");
  stores.peer_sessions = std::make_unique<Noted<InMemoryPeerSessions>>("peer_sessions", *threads);
  stores.rosters = std::make_unique<Noted<InMemoryGroupRosterStore>>("rosters", *threads);
  stores.threads = std::move(threads);
  stores.control_lane_seen = std::make_unique<Noted<InMemoryControlLaneSeenStore>>("control_lane_seen");
  stores.relay_grants = std::make_unique<Noted<InMemoryRelayGrantStore>>("relay_grants");
  stores.invite_links = std::make_unique<Noted<InMemoryGroupInviteLinkStore>>("invite_links");
  stores.group_missed = std::make_unique<Noted<GroupMissedMemory>>("group_missed");
  stores.thread_prefs = std::make_unique<Noted<InMemoryThreadLocalPrefsStore>>("thread_prefs");
  stores.thread_mentions = std::make_unique<Noted<InMemoryThreadMentionsStore>>("thread_mentions");
  stores.peer_cards = std::make_unique<Noted<InMemoryPeerCardStore>>("peer_card_rows");
  return stores;
}

TEST(ProfileDataTest, ClosesInTheOrderTheHubLetGoOfItsStores) {
  std::vector<std::string> closed;
  g_closed = &closed;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("pp_profile_" + util::GenerateUuid());
  auto opened = ProfileData::Open({.open_stores = &OpenNotedStores,
                                   .open_content_index = [](const std::string&) -> std::unique_ptr<IObjectIndex> {
                                     return std::make_unique<Noted<InMemoryObjectIndex>>("content");
                                   }},
                                  dir.string(), "");
  ASSERT_TRUE(opened);
  (*opened)->Close();
  EXPECT_EQ(closed, (std::vector<std::string>{"relay_grants", "rosters", "invite_links", "group_missed", "thread_prefs",
                                              "thread_mentions", "peer_card_rows", "content", "peer_sessions",
                                              "control_lane_seen", "threads"}));
  (*opened)->Close(); // idempotent
  opened->reset();
  EXPECT_EQ(closed.size(), 11u);
  g_closed = nullptr;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

} // namespace
} // namespace pp::messaging
