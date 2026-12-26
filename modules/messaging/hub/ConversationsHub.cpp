#include "messaging/hub/ConversationsHub.h"

#include "delivery/RelayInviteFact.h"
#include "delivery/DeviceFeaturesNotice.h"
#include "core/people/DeviceFeatures.h"
#include "messaging/attachments/SentRelayFile.h"
#include "messaging/attachments/FileAskAnswerer.h"
#include "messaging/attachments/FileOffers.h"

#include "core/tls/RelayClientHeader.h"

#include "conversation/GroupLinkJoinFamily.h"
#include "core/people/CardKeys.h"
#include "messaging/attachments/AttachmentContent.h"
#include "messaging/attachments/AttachmentFetch.h"
#include "delivery/types/MessagingLimits.h"
#include "content/AttachmentMetrics.h"
#include "content/AttachmentContentCipher.h"
#include "messaging/DeleteForEveryone.h"
#include "messaging/EditMessage.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"

#include "core/types/ProtocolIds.h"
#include "core/payment/PaymentPromiseLifecycle.h"
#include "core/payment/PaymentPromiseAvoid.h"
#include "pricing/PaymentPromiseWireCodec.h"
#include "pricing/PricingControlFamilies.h"
#include "conversation/GroupRosterSyncFamily.h"
#include "core/crypto/CryptoUtil.h"
#include "core/directory/DirectoryCodecs.h"
#include "common/ValueJson.h"

#include "core/people/ContactReachability.h"
#include "conversation/GroupInviteGate.h"
#include "conversation/GroupInviteStanding.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "core/net/AccountKeyResolver.h"
#include "account/hub/ContactCardExchange.h"
#include "account/hub/ContactRefreshWorkflow.h"
#include "delivery/PeerRequestAuth.h"
#include "core/people/RelayGrantSigner.h"
#include "core/people/PeerCards.h"

#include "delivery/hub/PushDeviceCoordinator.h"
#include "core/people/RegistrationStatus.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/error/AppError.h"
#include "core/types/Localized.h"
#include "core/types/MultiaddrPeerId.h"
#include "messaging/AttachmentCache.h"
#include "delivery/DirectChatTargetFromContact.h"
#include "delivery/ChatPayloadCodec.h"
#include "conversation/types/GroupTypes.h"
#include "delivery/types/SendRelayOptions.h"
#include "messaging/attachments/AttachmentClient.h"
#include "content/NodeRelayStore.h"
#include "content/RelayFileTransfer.h"
#include "core/net/BlobQuota.h"
#include "core/net/HttpClient.h"
#include "core/net/OrgBackendClientsImpl.h"
#include "core/net/ProfileIconClient.h"
#include "core/net/RegistrationClient.h"
#include "core/net/certificate/RelayOrigins.h"
#include "core/people/ContactIdentity.h"
#include "core/people/ContactTypes.h"
#include "core/runtime/AppLifecycle.h"
#include "core/runtime/BackgroundSyncScheduler.h"
#include "common/runtime/AppRuntime.h"
#include "common/SettledWait.h"
#include "common/StartupTiming.h"
#include "common/Utilities.h"

#include <algorithm>
#include <fstream>
#include <future>
#include <chrono>
#include <filesystem>
#include <unordered_set>

#include "common/ValueJson.h"
#include "common/LogText.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

/**
 * What this device can do (core/people/DeviceFeatures.h), on our card for our contacts' apps to read: a file
 * reference of version 2 and a blob fetched from a store by its id; the file ask.
 */
constexpr uint32_t kThisDeviceFeatures = kDeviceFeatureFileRefV2 | kDeviceFeatureFileAsk;

/** What our relays read of the hub's settings (RelayAccess::Settings). */
RelayAccess::Settings RelayAccessSettings(const HubSettings& settings) {
  return RelayAccess::Settings{.relay = settings.relay,
                               .relay_extra_base_urls = settings.relay_extra_base_urls,
                               .directory = settings.directory,
                               .registration = settings.registration,
                               .account_locker_url = settings.account_locker_url,
                               .client_compat_url = settings.client_compat_url,
                               .llm_token_url = settings.llm_token_url,
                               .developer_relays = settings.developer_relays,
                               .org_first_use = settings.org_first_use,
                               .org_relay_pending = settings.org_relay_pending,
                               .org_relay_certificate_b64 = settings.org_relay_certificate_b64};
}

} // namespace

ConversationsHub::ConversationsHub() : ConversationsHub(std::make_unique<SessionRuntimes>(), nullptr) {}

ConversationsHub::ConversationsHub(SessionRuntimes& runtimes) : ConversationsHub(nullptr, &runtimes) {}

ConversationsHub::ConversationsHub(std::unique_ptr<SessionRuntimes> own, SessionRuntimes* borrowed)
    : own_runtimes_(std::move(own)),
      runtimes_(borrowed != nullptr ? *borrowed : *own_runtimes_),
      system_controls_(runtimes_.system_controls),
      signing_key_store_(runtimes_.signing_keys),
      relays_(runtimes_.relays),
      registrations_(runtimes_.registrations),
      own_account_(runtimes_.own_account),
      known_people_(runtimes_.known_people),
      link_status_(runtimes_.link_status) {
  redirectLogger("ConversationsHub");
  // The runtimes are the session's: the hub answers their ports for its life (UnhookRuntimes).
  relays_.SetPorts(RelayAccessPorts());
  registrations_.SetPorts(ProviderRegistrationsPorts());
  own_account_.SetPorts(OwnAccountPorts());
  known_people_.SetPorts(KnownPeoplePorts());
  // The status line's port is bound to each orchestrator while it lives (BindLinkStatus / UnbindLinkStatus).
}

void ConversationsHub::SetLifecycleListener(HubLifecycleListener* listener) {
  listener_.store(listener, std::memory_order_release);
}

void ConversationsHub::NotifyMessagingBuilt() {
  // The session points the mesh objects at the new orchestrator first, then its participants hear.
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnMessagingBuilt();
  }
}

void ConversationsHub::NotifyPolicyPrefs(const PolicyPrefs& prefs) {
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnPolicyPrefs(prefs);
  }
}

bool ConversationsHub::NetworkRuns() const {
  return mesh_owner_ && mesh_owner_->Running();
}

bool ConversationsHub::AttachToMesh() {
  if (shutdown_requested_.load(std::memory_order_acquire) || !messaging_ready_) {
    return false;
  }
  if (NetworkRuns()) {
    if (auto attached = AttachAmpMessagingStack(); !attached) {
      log().warning << "AttachAmpMessagingStack failed: " << attached.error().message;
      mesh_ready_ = false;
    } else {
      mesh_ready_ = true;
    }
  } else {
    mesh_ready_ = false;
  }
  NotifyMeshReady();
  return true;
}

void ConversationsHub::DetachFromMesh() {
  // Our node relays' clients open on the node's ports: detached first (a poll still holding one is refused without
  // touching them); their inboxes and registrations are rebuilt at the next attach.
  relays_.NodeRelays().DetachMesh();
  ReleaseTransportHolders();
  if (mesh_messaging_) {
    mesh_messaging_->DetachAmpTransports(); // the network's node goes after everything on it
  }
}

void ConversationsHub::ReleaseTransportHolders() {
  // The hub's holders of the peer blob transport let go of it before it goes (at a detach, and at a re-attach, which
  // replaces it): the profile key's consumers and the downloads' peer client. WireAttachmentDownloads hands the new
  // one out again. A tidy-up: the downloads keep the client weakly, and the detach stops the transport, an empty shell
  // to a job still holding it (PeerTransports). Unregistered first, it is handed no key after the stop.
  if (!mesh_messaging_) {
    return;
  }
  if (const auto peer_blob = mesh_messaging_->PeerBlobService(); peer_blob && secrets_ != nullptr) {
    secrets_->UnregisterDekConsumer(peer_blob.get());
  }
  if (attachment_downloads_) {
    attachment_downloads_->SetPeerClient({});
  }
}

ConversationsHub::~ConversationsHub() {
  transfer_lane_.Shutdown(); // before any member a transfer job uses goes away
  Shutdown();
  UnhookRuntimes();
}

void ConversationsHub::UnhookRuntimes() {
  // The session's runtimes outlive the hub: nothing they keep may reach it once it is gone (their ports and the relay
  // signer capture it). After Shutdown: nothing of theirs runs for the hub any more.
  relays_.SetSigner({});
  relays_.NodeRelays().SetOnMail({});
  relays_.NodeRelays().SetAccountPorts({});
  link_status_.SetPorts({});
  known_people_.SetPorts({});
  own_account_.SetPorts({});
  registrations_.SetPorts({});
  relays_.SetPorts({});
}

void ConversationsHub::WireRelayAuthSigner() {
  if (!identity_) {
    return;
  }
  // It signs with the identity the hub holds now (SetSigningIdentity follows identity_), from any thread, and holds
  // only the shared slot: once the identity is gone a client still holding the signer gets the signer's error.
  relays_.SetSigner([held = signing_identity_](const std::vector<uint8_t>& sign_bytes) -> Roe<std::string> {
    std::shared_lock lock(held->mu);
    if (held->identity == nullptr) {
      return Error("Relay auth signer not configured");
    }
    return held->identity->SignBytes(sign_bytes);
  });
}

void ConversationsHub::SetSigningIdentity(IdentityStore* identity) {
  std::unique_lock lock(signing_identity_->mu); // waits for a signing in progress (local crypto, no network)
  signing_identity_->identity = identity;
}

void ConversationsHub::UpdateOrgBackendClients(const HubSettings& settings) {
  const RelayAccess::Settings relay_settings = RelayAccessSettings(settings);
  relays_.ApplyClients(relay_settings);
  own_account_.UseLockerClient();
  // Before the card lists them: each relay's address names its relay id.
  relays_.ExpectRelayIdentities(relay_settings);
  (void)own_account_.SetCardRelays();
  WireOurRelays();
  relays_.CheckRelayIdentitiesSoon();
}

void ConversationsHub::WireOurRelays() {
  // Our other relays' registrations follow the list first; their inboxes are messaging's to poll.
  registrations_.WireOtherRelays();
  std::vector<RelayInbox> inboxes = relays_.Inboxes();
  known_people_.UseOurRelays(); // the contact page's Refresh asks them after the contact's own relays
  if (!mesh_messaging_) {
    return;
  }
  mesh_messaging_->SetCardDirectories(known_people_.CardDirectories());
  mesh_messaging_->SetRelayClients({.preferred = relays_.Relay(),
                                    .history = relays_.Clients().HistoryRelay(),
                                    .sender = &relays_.Clients().Sender(),
                                    .inboxes = std::move(inboxes)});
}

void ConversationsHub::SetOnOurRelaysChanged(std::function<void()> callback) {
  relays_.SetOnOurRelaysChanged(std::move(callback));
}

void ConversationsHub::SetOnOrgRelayRequiresUpgrade(std::function<void()> callback) {
  relays_.SetOnOrgRelayRequiresUpgrade(std::move(callback));
}

void ConversationsHub::OfferOrgRelayCertificate(const std::string& certificate_b64) {
  relays_.OfferOrgRelayCertificate(certificate_b64);
}

void ConversationsHub::RegisterOnOtherRelaysSoon() {
  registrations_.RegisterOnOtherRelaysSoon();
}

std::vector<std::string> ConversationsHub::OurRelayOrigins() const {
  return relays_.OurRelayOrigins();
}

std::shared_ptr<IRelayClient> ConversationsHub::OurRelayClient(const std::string& origin) const {
  return relays_.OurRelayClient(origin);
}

std::vector<std::pair<std::string, std::shared_ptr<IPushDeviceClient>>> ConversationsHub::OtherRelayPushDevices() {
  return relays_.OtherRelayPushDevices();
}

void ConversationsHub::InstallOrgBackendClients(const HubSettings& settings) {
  relays_.AllowLocalRelays(settings.developer_relays); // a relay the person added: public addresses otherwise
  UpdateOrgBackendClients(settings);
}

void ConversationsHub::OnLocalNetworkChanged(const NetworkChange& change) {
  // The session: the mesh re-validates, then what rides it hears with the mesh's view.
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnLocalNetworkChanged(change);
  }
  {
    // A tunnel with nothing under it (airplane mode, VPN still on) counts as offline for the status line.
    const bool linked = change.current.online && !change.current.tunnel_only;
    if (link_status_.OnNetwork(linked)) {
      if (linked) {
        relays_.RecheckRelayIdentitiesSoon(); // a relay not checked while offline is asked now, not after its backoff
        own_account_.RetryOwnCardRecoverySoon(); // and a card of ours still to get back
      }
    }
  }
  // Offline or an unknown link keeps the last known kind of network.
  if (const AutoDownloadNetwork network = AutoDownloadNetworkOf(change.current, host_.mobile);
      network != AutoDownloadNetwork::Unknown) {
    attachment_network_.store(network);
    AppRuntime::PostUI([this]() { FeedAttachmentNetwork(); }); // where the policy is applied
  }
}

void ConversationsHub::RequestShutdown() {
  shutdown_requested_.store(true, std::memory_order_release);
  // Unblock circuit / dial waits inside an in-flight StartMesh / EnsureMessagingReady.
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnShutdownRequested();
  }
}

void ConversationsHub::CancelShutdownRequest() {
  shutdown_requested_.store(false, std::memory_order_release);
}

void ConversationsHub::DiscardMessagingBringUp() {
  StopCoordinatorTimers();
  if (router_) {
    router_->SetOnLocalAction(nullptr);
    router_->SetSharedAiConfirmCallback(nullptr);
    router_.reset();
  }
  if (actions_) {
    actions_->SetOnActionMessage(nullptr);
    actions_.reset();
  }
  if (mesh_messaging_) {
    mesh_messaging_->SetOnRelayPollChanged(nullptr);
    mesh_messaging_->SetOnRelayNotRegistered(nullptr);
    InvalidateRelayRegistrationSignals();
    mesh_messaging_->SetOnMessagesChanged(nullptr);
    mesh_messaging_->SetOnDeliveryNotice(nullptr);
    mesh_messaging_->SetOnSiblingCopy(nullptr);
    mesh_messaging_->SetOnBackgroundUnread(nullptr);
    mesh_messaging_->SetGroupMembership(nullptr);
    mesh_messaging_->SetOnSiblingNotice(nullptr);
    mesh_messaging_->OwnAccountCards().SetOnDeviceJoined(nullptr);
    mesh_messaging_->SetOnInboxPolled(nullptr);
    mesh_messaging_->SetOnOwnCardChanged(nullptr);
    mesh_messaging_->SetAttachmentDownloads(nullptr);
  }
  if (attachment_downloads_) {
    attachment_downloads_->SetNodeStores({});
  }
  if (inbox_) {
    inbox_->SetGroupMembership(nullptr);
    inbox_->SetAttachmentDownloads(nullptr);
    inbox_->SetCancelPendingSend(nullptr);
    inbox_->SetFileAskSenders(nullptr);
  }
  system_controls_.Unbind(kGroupRosterSyncFamily);
  system_controls_.Unbind(kCopyAskFamily);
  system_controls_.Unbind(kCardAskFamily);
  system_controls_.Unbind(kGroupLinkJoinFamily);
  system_controls_.Unbind(relay_grant::kFamily);
  system_controls_.Unbind(relay_invite::kFamily);
  system_controls_.Unbind(device_features::kFamily);
  system_controls_.Unbind(kFileAskFamily);
  system_controls_.Unbind(kFileOfferFamily);
  relays_.Clients().SetRelaySendHooks({});
  relays_.Clients().Sender().SetRoutes({});
  relays_.Clients().Sender().SetOnCopyAccepted(nullptr);
  if (peer_cards_) {
    peer_cards_->SetOnDevicesAdded(nullptr);
    peer_cards_->SetOnDevicesRemoved(nullptr);
  }
  if (watched_cards_) {
    watched_cards_->Watch(nullptr, nullptr); // it calls into the messaging that goes below
  }
  own_account_.CloseLocker();
  DropGroupAssets();
  group_links_.reset();
  CloseGroups();
  group_membership_.reset();
  group_messaging_.reset();
  // Unregister DEK consumers before StopMesh: DetachAmpTransports stops peer_blob.
  if (secrets_ != nullptr) {
    if (attachment_downloads_) {
      secrets_->UnregisterDekConsumer(attachment_downloads_.get());
    }
    if (mesh_messaging_) {
      if (const auto peer_blob = mesh_messaging_->PeerBlobService()) {
        secrets_->UnregisterDekConsumer(peer_blob.get());
      }
    }
  }
  HubLifecycleListener* const listener = Listener();
  if (listener) {
    listener->StopMesh(); // the session stops the mesh; messaging's transports detach on its way down
    listener->OnMessagingDropped();
  }
  UnbindLinkStatus();
  mesh_messaging_.reset();
  messaging_ready_ = false;
  mesh_ready_ = false;
}

bool ConversationsHub::IsContactReachable(const Contact& contact) const {
  bool keys_known = false;
  if (account_keys_) {
    if (auto account = ContactAccountId(contact)) {
      keys_known = static_cast<bool>(
          account_keys_->KeptSigning().Resolve(ContactIdKindToString(core::ContactIdKind::Account), *account));
    }
  }
  return IsContactReachableForMessaging(contact, relays_.Relay() != nullptr, keys_known);
}

void ConversationsHub::OpenOurRelays(const HubSettings& settings) {
  // The pins, My relays (its list, seeded once from the deployment's relay and config) and our other relays'
  // registrations, before the clients are built (each signs for its relay's pin).
  relays_.Open(RelayAccessSettings(settings), data_dir_, MyRelaysPorts());
  registrations_.Open(*identity_, data_dir_);
}

RelayAccess::Ports ConversationsHub::RelayAccessPorts() {
  RelayAccess::Ports ports;
  ports.stopping = [this]() { return shutdown_requested_.load(std::memory_order_acquire); };
  ports.messaging_ready = [this]() { return IsMessagingReady(); };
  ports.registrations = &registrations_; // the account's: RelayAccess asks it of our relays' registrations
  ports.pins_settled = [this]() { own_account_.OnRelayPinsSettled(); };
  ports.account_id = [this]() -> std::string {
    auto identity = identity_ ? identity_->Get() : Roe<LocalIdentity>(Error("no identity"));
    return identity ? identity->account_id : std::string();
  };
  return ports;
}

ProviderRegistrations::Ports ConversationsHub::ProviderRegistrationsPorts() {
  ProviderRegistrations::Ports ports;
  ports.stopping = [this]() { return shutdown_requested_.load(std::memory_order_acquire); };
  ports.initialized = [this]() { return IsInitialized(); };
  ports.messaging_ready = [this]() { return IsMessagingReady(); };
  ports.identity = [this]() { return identity_; };
  // What the owner publishes for us (none to a narrower audience than everyone: the owner decides; privacy Y2).
  ports.listen_addrs = [this]() {
    return mesh_owner_ ? mesh_owner_->PublishedAddresses() : std::vector<std::string>{};
  };
  ports.card = [this]() { return own_account_.RegistrationCard(); }; // our card is the account's own to issue
  ports.binding_stored = [this]() { own_account_.PublishAccountLockerSoon(); };
  ports.kept_card = [this](const std::string& account) -> std::optional<AccountCard> {
    if (const auto identity = identity_ ? identity_->Get() : Roe<LocalIdentity>(Error("no identity"));
        identity && identity->account_id == account) {
      const auto own = own_account_.RegistrationCard().account_card;
      const auto card = own ? AccountCardFromJson(*own) : Roe<AccountCard>(Error("no card of ours yet"));
      return card ? std::optional<AccountCard>(*card) : std::nullopt;
    }
    const auto kept = account_keys_ ? account_keys_->Kept(account) : Roe<std::optional<PeerCardRecord>>(std::nullopt);
    return kept && *kept ? (*kept)->newest_card : std::nullopt;
  };
  // A provider revoked this account (PROVIDER_RECEIPT.md § Revoke): its relays we use go, as an ended invite's do.
  ports.provider_revoked = [this](const std::string& provider) {
    AppRuntime::PostWorkerNormal([this, provider]() {
      NodeRelaysWorkflow* const workflow = relays_.NodeRelays().Workflow();
      if (workflow == nullptr || shutdown_requested_.load(std::memory_order_acquire)) {
        return;
      }
      for (const RelayId& relay_id : relays_.NodeRelays().OwnedBy(provider)) {
        (void)workflow->Remove(relay_id); // never ours: a provider does not revoke its own account
      }
    });
  };
  return ports;
}

OwnAccount::Ports ConversationsHub::OwnAccountPorts() {
  OwnAccount::Ports ports;
  ports.stopping = [this]() { return shutdown_requested_.load(std::memory_order_acquire); };
  ports.initialized = [this]() { return IsInitialized(); };
  ports.messaging_ready = [this]() { return IsMessagingReady(); };
  ports.identity = [this]() { return identity_; };
  ports.contacts = [this]() { return contacts_; };
  ports.secrets = [this]() { return secrets_; };
  // Our own card is people's OwnCards, held by the orchestrator (messaging's): none before it is built.
  ports.own_cards = [this]() -> OwnCards* { return mesh_messaging_ ? &mesh_messaging_->OwnAccountCards() : nullptr; };
  ports.account_keys = [this]() { return account_keys_; };
  ports.card_directories = [this]() { return known_people_.CardDirectories(); }; // contacts' cards are asked there too
  ports.notify_contacts_of_devices = [this](const std::vector<std::string>& accounts) {
    if (mesh_messaging_) {
      mesh_messaging_->NotifyContactsOfDevices(accounts);
    }
  };
  ports.nudge_siblings = [this]() {
    if (mesh_messaging_) {
      mesh_messaging_->NudgeSiblings();
    }
  };
  ports.peer_cards = [this]() { return peer_cards_; };
  ports.system_device_name = [this]() { return config_.system_device_name; };
  ports.locker_sources = [this]() { return LockerSources(); };
  ports.take_grants = [this](const std::vector<AccountStateGrant>& grants, const bool look_up_keys) {
    TakeLockerGrants(grants, look_up_keys);
  };
  ports.resume_group_checks = [this]() { ResumeGroupRosterChecks(); };
  ports.peer_icons_changed = [this]() { NotifyPeerIconsChanged(); };
  ports.notify_own_devices = [this](const ThreadMessage& notice) -> Roe<void> {
    return mesh_messaging_ ? mesh_messaging_->NotifyOwnDevices(notice) : Roe<void>(Error("messaging is down"));
  };
  return ports;
}

KnownPeople::Ports ConversationsHub::KnownPeoplePorts() {
  KnownPeople::Ports ports;
  ports.stopping = [this]() { return shutdown_requested_.load(std::memory_order_acquire); };
  ports.identity = [this]() { return identity_; };
  ports.contacts = [this]() { return contacts_; };
  ports.account_keys = [this]() { return account_keys_; };
  ports.directories = [this]() { return config_.directory; };
  ports.fetch_card = [this](const std::string& peer_id, const std::string& account_id,
                            std::function<void(Roe<PeerCardRecord>)> done) {
    // On the hub's thread, with the address book as it is now: a contact just added (a scanned QR code) is
    // one we may dial — the republish its add posted may not have run yet.
    AppRuntime::PostUI([this, peer_id, account_id, done = std::move(done)]() mutable {
      if (!mesh_messaging_ || shutdown_requested_.load(std::memory_order_acquire)) {
        done(Error("Messaging not ready"));
        return;
      }
      if (HubLifecycleListener* listener = Listener()) {
        listener->RepublishAddressDisclosure();
      }
      mesh_messaging_->AccountCards().Fetch(peer_id, account_id, std::move(done));
    });
  };
  ports.contact_routes_changed = [this](const Contact& contact) {
    if (mesh_messaging_) {
      mesh_messaging_->RegisterContactDirectEndpoints(contact);
    }
  };
  ports.peer_icons_changed = [this]() { NotifyPeerIconsChanged(); };
  return ports;
}

void ConversationsHub::OpenContactCards() {
  known_people_.Open(*contacts_, *account_keys_, data_dir_, config_.developer_relays);
  own_account_.Open(data_dir_); // our own photo, when it was set on another device of the account
}

Roe<void> ConversationsHub::Initialize(const HubSettings& settings, ProfileData& profile) {
  if (initialized_) {
    return {};
  }
  if (own_runtimes_) {
    own_runtimes_->OpenProfile(profile); // a hub built alone stands in for the session's OpenProfile
  }
  // Profile reset re-initializes the same hub after Shutdown — without this StartMesh refused
  // forever with "shutdown in progress".
  shutdown_requested_.store(false, std::memory_order_release);

  config_ = settings;
  policy_ = settings.policy;
  // The profile's stores and data objects, opened by the session: borrowed until Shutdown. Taken before anything reads
  // them: after a failed Initialize the hub still held the profile the session has freed since.
  data_dir_ = profile.data_dir;
  profile_id_ = profile.profile_id;
  store_ = profile.threads.get();
  psk_store_ = profile.peer_sessions.get();
  control_lane_seen_ = profile.control_lane_seen.get();
  relay_grants_ = profile.relay_grants.get();
  group_roster_ = profile.rosters.get();
  invite_links_ = profile.invite_links.get();
  group_missed_ = profile.group_missed.get();
  group_asset_store_ = profile.group_assets.get();
  thread_prefs_ = profile.thread_prefs.get();
  thread_mentions_ = profile.thread_mentions.get();
  content_ = profile.content;
  at_rest_ = profile.at_rest;
  message_store_bytes_ = profile.message_store_bytes;
  contacts_ = profile.contacts.get();
  identity_ = profile.identity.get();
  SetSigningIdentity(identity_);
  initiation_billing_ = profile.initiation_billing.get();
  payment_promises_ = profile.payment_promises.get();
  peer_cards_ = profile.peer_cards.get();
  watched_cards_ = profile.watched_cards.get();
  backend_data_dir_ = profile.backend_data_dir;
  // The session published the mesh config and who may learn our address before this (it opened the profile).
  contacts_->SetOnChanged([this]() {
    // Contacts decide who may learn our address: the session republishes it on every change.
    if (HubLifecycleListener* listener = Listener()) {
      listener->OnContactsChanged();
    }
    own_account_.PublishAccountLockerSoon();
    AppRuntime::PostUI([this]() {
      if (!shutdown_requested_.load(std::memory_order_acquire)) {
        DropDownloadsOfGoneContacts(); // every way of removing or blocking a contact ends in this store
      }
    });
    SweepRelayGrantsSoon(); // a contact added gets a grant; one blocked, none renewed
    std::function<void()> on_contacts_changed;
    {
      std::lock_guard lock(contacts_changed_mu_);
      on_contacts_changed = on_contacts_changed_;
    }
    if (on_contacts_changed) {
      on_contacts_changed();
    }
  });
  auto_download_senders_.Reset(*contacts_);
  OpenOurRelays(settings);

  InstallOrgBackendClients(settings);

  // The account locker keeps every group: republish it on any roster change.
  group_roster_->SetOnChanged([this](const GroupRosterChange& change) {
    own_account_.PublishAccountLockerSoon();
    if (!change.member_gone.empty() && mesh_messaging_ && grant_peers_ && !grant_peers_->Granted(change.member_gone)) {
      mesh_messaging_->RelayGrants().Stop(change.member_gone); // removed, and no other reason to grant them
    }
    SweepRelayGrantsSoon(); // a member who joined gets a grant
    if (mesh_messaging_) {
      mesh_messaging_->DecideHeldMentions(change.group_id); // a check that settled decides its held mentions
      if (LateCopies* late = mesh_messaging_->Late(); late && (change.ended || !change.member_gone.empty())) {
        late->Gone(change.group_id, change.ended ? std::string() : change.member_gone);
      }
    }
    if (const std::shared_ptr<GroupAssets> pictures = GroupPictures()) {
      pictures->Follow(change.group_id); // a new statement, a member gone: another picture may count
    }
    if (HubLifecycleListener* listener = Listener()) {
      listener->OnGroupRosterChanged(change);
    }
  });
  // The session's participants open their stores; then the directory's mesh nodes start (the session's mesh).
  if (HubLifecycleListener* listener = Listener()) {
    if (auto opened = listener->OnStoresOpened(); !opened) {
      CloseRuntimesOfAFailedInitialize();
      return opened.error();
    }
  }
  group_invite_gate_ = std::make_unique<GroupInviteGate>(InviterStandingFromContacts(*contacts_), *group_roster_);
  group_invite_gate_->SetInLiveSession(in_live_session_);
  // The directory nicknames are the session's (its runtimes' profile part, opened before this): borrowed until Shutdown.
  directory_shadows_ = runtimes_.directory_shadows.get();
  peer_labels_ =
      std::make_unique<PeerDisplayResolver>(*contacts_, PeerDisplaySourcesFrom(*directory_shadows_, group_roster_));
  inbox_ = std::make_unique<InboxController>(*store_, *contacts_, *peer_labels_, directory_shadows_);
  inbox_->SetSystemControls(&system_controls_);
  inbox_->SetThreadMentions(thread_mentions_);
  directory_shadows_->SetOnUpdated([this]() {
    if (inbox_) {
      inbox_->NotifyThreadChanged();
    }
  });
  directory_shadows_->SetOnHitCached([this](const core::DirectoryHit& hit) {
    known_people_.OnDirectoryHitCached(hit); // its photo, and the nickname of a contact added from a bare id
    if (!initiation_billing_) {
      return;
    }
    // The entry's floor counts only while no card of the account is known (its card's speaks over it).
    const std::string person_id = PrimaryAccountIdFromHit(hit).value_or(std::string());
    if (!person_id.empty()) {
      (void)initiation_billing_->SetFloor(person_id, hit.initiation_floor);
    }
  });

  if (secrets_ != nullptr) {
    secrets_->RegisterDekConsumer(identity_);
    for (IDekConsumer* at_rest : at_rest_) {
      secrets_->RegisterDekConsumer(at_rest);
    }
    if (HubLifecycleListener* listener = Listener()) {
      listener->RegisterDekConsumers(*secrets_);
    }
    // Initialized while the vault is open (Reset chats): the new stores get the key now, so the chat store opens.
    if (secrets_->IsUnlocked()) {
      (void)secrets_->RedistributeUnlockedDek();
    }
  }
  // The key resolver is the session's (its runtimes' profile part, on the kept cards): borrowed until Shutdown. Before
  // the pricing families: the payment-promise family checks a counterparty's signature with it.
  account_keys_ = runtimes_.account_keys.get();
  account_keys_->SetOwnAccount([this]() { return OwnAccountId(); }); // our own card is our devices' only
  BindPricingFamilies();
  // The account locker keeps how new each account's newest card is (a restored device refuses older ones).
  peer_cards_->SetOnNewerCard([this]() { own_account_.PublishAccountLockerSoon(); });
  kept_cards_loaded_ = false; // read at the first EnsureMessagingReady (the cards are in the chat store)
  WireCardReaders();
  OpenContactCards();

  // The messaging stack, relay-capable once the profile unlocks (no Amp until the mesh is up).
  BuildMessagingObjects();

  messaging_ready_ = false;
  if (lifecycle_background_id_ == 0) {
    lifecycle_background_id_ = AppLifecycle::AddBackgroundListener([this]() { OnAppBackground(); });
    lifecycle_foreground_id_ = AppLifecycle::AddForegroundListener([this]() { OnAppForeground(); });
  }
  initialized_ = true;
  return {};
}

void ConversationsHub::CloseRuntimesOfAFailedInitialize() {
  // What Initialize opened of the session's runtimes before it failed, closed in Shutdown's order: My relays, then our
  // other relays' registrations (they sign with the identity), then the clients and the pins. The next opening frees
  // this profile, its identity with it, before Initialize opens them again: nothing may hold the identity meanwhile.
  relays_.CloseWorkflows();
  registrations_.Close();
  relays_.CloseClients();
  // The runtimes' identity ports read the hub's: none now (the other stores stay borrowed, as the hub kept them).
  SetSigningIdentity(nullptr); // before the identity goes: no signing reaches it after this
  identity_ = nullptr;
}

void ConversationsHub::WireCardReaders() {
  known_people_.WireCardReaders(); // a directory lookup's card, kept once it verifies
  // A stranger's price is its newest kept card's, read when the chat or a call decides it.
  initiation_billing_->SetCardFloors([this](const std::string& peer) -> std::optional<InitiationCardFloor> {
    if (!account_keys_ || !IsAccountIdentityValue(peer)) {
      return std::nullopt;
    }
    auto kept = account_keys_->Kept(peer);
    if (!kept || !*kept) {
      return std::nullopt;
    }
    const std::optional<int64_t> floor = KeptInitiationFloor(**kept);
    if (!floor) {
      return std::nullopt; // only a key card known
    }
    return InitiationCardFloor{.floor_minor = *floor, .issued_at = (*kept)->issued_at};
  });
}

void ConversationsHub::UnwireCardReaders() {
  known_people_.UnwireCardReaders();
  if (initiation_billing_) {
    initiation_billing_->SetCardFloors(nullptr);
  }
}

void ConversationsHub::SetOnMessagingReady(std::function<void()> callback) {
  on_messaging_ready_ = std::move(callback);
}

void ConversationsHub::SetOnMeshReady(std::function<void()> callback) {
  on_mesh_ready_ = std::move(callback);
}

void ConversationsHub::SetOnParticipantWake(std::function<void()> callback) {
  on_participant_wake_ = std::move(callback);
}

void ConversationsHub::SetOnAccountDevicesRemoved(std::function<void(const std::string& account_id)> callback) {
  on_account_devices_removed_ = std::move(callback);
}

void ConversationsHub::NotifyMessagingReady() {
  if (!on_messaging_ready_) {
    return;
  }
  // EnsureMessagingReady may run on the IO thread (PIN unlock); UI bindings must run on UI.
  if (AppRuntime::CurrentlyOnUI()) {
    on_messaging_ready_();
    return;
  }
  AppRuntime::PostUI([this]() {
    if (on_messaging_ready_) {
      on_messaging_ready_();
    }
  });
}

void ConversationsHub::NotifyMeshReady() {
  if (!on_mesh_ready_) {
    return;
  }
  if (AppRuntime::CurrentlyOnUI()) {
    on_mesh_ready_();
    return;
  }
  AppRuntime::PostUI([this]() {
    if (on_mesh_ready_) {
      on_mesh_ready_();
    }
  });
}

AccountLockerWorkflow::Sources ConversationsHub::LockerSources() {
  return AccountLockerWorkflow::Sources{
      .groups = [this]() -> Roe<std::vector<AccountStateGroup>> {
        return group_membership_ ? group_membership_->StateGroups()
                                 : Roe<std::vector<AccountStateGroup>>(std::vector<AccountStateGroup>{});
      },
      .card_floors = [this]() -> Roe<std::vector<PeerCardFloor>> {
        return peer_cards_ ? peer_cards_->NewestKnown() : Roe<std::vector<PeerCardFloor>>(std::vector<PeerCardFloor>{});
      },
      .take_dissolved =
          [this](const std::vector<AccountStateGroup>& groups) {
            if (group_membership_) {
              for (const AccountStateGroup& group : groups) {
                group_membership_->EndDissolvedFromLocker(group);
              }
            }
          },
      .take_groups =
          [this](const std::vector<AccountStateGroup>& groups) {
            if (!group_membership_) {
              return;
            }
            std::vector<std::string> restored;
            for (const AccountStateGroup& group : groups) {
              if (auto recreated = group_membership_->RestoreGroup(group); recreated) {
                restored.push_back(group.group_id);
              } else {
                log().warning << "Group not taken from the locker group=" << group.group_id << ": "
                              << recreated.error().message;
              }
            }
            // Their chats are new rows with no message yet: the Chats list (and Contacts → Groups) is drawn again
            // now, not at the next message or relaunch.
            if (!restored.empty() && mesh_messaging_) {
              mesh_messaging_->NotifyMessagesChanged();
            }
            // Their members are checked (the roster statement is verified) and their message flow starts from now.
            AppRuntime::PostWorkerNormal([this, restored]() {
              for (const std::string& group_id : restored) {
                if (group_membership_ && !shutdown_requested_.load(std::memory_order_acquire)) {
                  (void)group_membership_->StartRosterCheck(group_id);
                }
              }
            });
          },
      .grants = [this]() -> Roe<std::vector<AccountStateGrant>> {
        if (!mesh_messaging_) {
          return std::vector<AccountStateGrant>{};
        }
        auto held = mesh_messaging_->RelayGrants().ReceivedForLocker();
        if (!held) {
          return held.error();
        }
        std::vector<AccountStateGrant> grants;
        for (const RelayGrant& grant : *held) {
          grants.push_back(RelayGrantToLocker(grant));
        }
        return grants;
      },
      // A sync: kept keys only (it runs under the locker's lock; a grantor not kept yet is taken at the next).
      .take_grants = [this](const std::vector<AccountStateGrant>& grants) { TakeLockerGrants(grants, false); }};
}

void ConversationsHub::WireMyRelaysHooks() {
  // My relays: each poll says whether the relay answered; a linked device follows the main device's list.
  mesh_messaging_->SetOnInboxPolled([this](const std::string& origin, const bool ok) {
    if (const auto relays = relays_.MyRelays()) {
      relays->NotePolled(origin, ok, util::NowUnixMs());
    }
  });
  // Our card changed: our devices' listeners hear, and a linked device follows the main device's list (OwnAccount).
  mesh_messaging_->SetOnOwnCardChanged([this](const AccountCard& card) { own_account_.OnOwnCardChanged(card); });
}

void ConversationsHub::BindLinkStatus() {
  // The status line's relay health and the orchestrator's go back to Unknown together (no callback). The port holds the
  // orchestrator's delivery, not the hub: the status line calls it from any thread (the OS monitor's) under its lock.
  DeliveryHost& delivery = mesh_messaging_->Delivery();
  link_status_.SetPorts(LinkStatus::Ports{.reset_relay_health = [&delivery]() { delivery.ResetRelayPoll(); }});
}

void ConversationsHub::UnbindLinkStatus() {
  // Under the status line's lock: a report in progress (another thread) finishes first, none starts after.
  link_status_.SetPorts({});
}

void ConversationsHub::BuildMessagingObjects() {
  // The records' network on the owner's mesh (none: no owner, relay messaging only).
  MeshDeliveryOrchestrator::BuildNetwork build_network;
  if (mesh_owner_) {
    build_network = [owner = mesh_owner_](RecordsNetwork::Stores stores) { return owner->BuildRecordsNetwork(stores); };
  }
  mesh_messaging_ = std::make_unique<MeshDeliveryOrchestrator>(*store_, *contacts_, *identity_, relays_.Relay(),
                                                               *inbox_, *account_keys_, *psk_store_, *group_roster_,
                                                               group_invite_gate_.get(), build_network);
  BindLinkStatus();
  own_account_.SetCardRelays();                           // before the first card is asked for
  own_account_.DeviceFeatures().Set(kThisDeviceFeatures); // so is what this device can do
  // Another relay of ours is polled once it holds our registration.
  mesh_messaging_->SetInboxReady([this](const std::string& origin) {
    const auto registrations = OtherRelayRegistrations();
    return registrations && registrations->Registered(origin);
  });
  // The mailbox each inbox's cursor counts in: the registration we hold there (a fresh one is a new mailbox) — the
  // identity's at the preferred relay, the one each other relay answered there.
  mesh_messaging_->SetInboxMailbox([this](const std::string& origin, const bool preferred) -> std::string {
    if (!preferred) {
      const auto registrations = OtherRelayRegistrations();
      return registrations ? registrations->RegistrationId(origin) : std::string();
    }
    auto identity = Identity().Get();
    if (!identity ||
        (!identity->registered_backend_url.empty() && !SameRelay(identity->registered_backend_url, origin))) {
      return {}; // made at another relay (the preferred one is changing): unknown, the cursor kept stays
    }
    return identity->registration_id;
  });
  mesh_messaging_->SetSystemControls(&system_controls_);
  // The relay's poll results feed the status line; a fresh orchestrator starts with no result.
  mesh_messaging_->SetOnRelayPollChanged(
      [this](const MeshDeliveryOrchestrator::RelayPollState health) { OnRelayPollChanged(health); });
  // The relay does not know this account: the UI decides whether to register again or to ask.
  relays_.NewRelayRegistrationSession(); // a post a teardown dropped must not hold the next session's back
  mesh_messaging_->SetOnRelayNotRegistered(
      [this]() { relays_.PostRelayRegistrationSignal(RelayRegistrationSignal::NotRegistered); });
  link_status_.NewSession(); // messaging is up: the 5 s clock for the first poll result starts now
  mesh_messaging_->SetThreadMentions(thread_mentions_);
  // Our device list changed: our address goes to our other devices too.
  mesh_messaging_->SetOnOwnDevicesChanged([this]() {
    if (HubLifecycleListener* listener = Listener()) {
      listener->RepublishAddressDisclosure();
    }
  });
  // A device with no link up is reached through the seed it is parked on (on the hub's thread).
  mesh_messaging_->AccountCards().SetReach([this](const std::string& peer_id, std::function<void(bool)> done) {
    AppRuntime::PostUI([this, peer_id, done = std::move(done)]() {
      if (!NetworkRuns() || !mesh_ready_) {
        done(false);
        return;
      }
      mesh_messaging_->Network().ReachDevice(peer_id, done);
    });
  });
  mesh_messaging_->SetProfileDataDir(data_dir_);
  WireOurRelays(); // the inboxes keep their cursors in the profile
  mesh_messaging_->SetContent(content_);
  mesh_messaging_->SetControlLaneSeen(control_lane_seen_);
  mesh_messaging_->KeepMissedCopies(group_missed_);
  if (watched_cards_) {
    LateCopies* late = mesh_messaging_->Late();
    watched_cards_->Watch([late](const std::string& account) { return late->WaitsFor(account); },
                          [late](const std::string& account) { late->CardChanged(account); });
  }
  mesh_messaging_->SetInitiationBillingStore(initiation_billing_);
  WireAttachmentDownloads();
  CleanStaleAttachmentFiles(); // once per start: staged sends older than a day, half-finished downloads
  group_messaging_ = std::make_unique<HubGroupMembershipMessaging>(*mesh_messaging_);
  group_membership_ = std::make_unique<GroupMembershipWorkflow>(*store_, *contacts_, *identity_, *group_roster_,
                                                                *group_invite_gate_, *group_messaging_, *account_keys_);
  inbox_->SetGroupMembership(group_membership_.get());
  mesh_messaging_->SetGroupMembership(group_membership_.get());
  // A message deleted here takes an unsent edit of ours with it (wired with each orchestrator, cleared with it).
  inbox_->SetCancelPendingSend([this](const std::string& message_id) {
    if (mesh_messaging_) {
      mesh_messaging_->CancelPendingSend(message_id);
    }
  });
  inbox_->SetFileAskSenders(FileAskSenders());
  BindGroupRosterSyncFamily();
  BindCopyAskFamily();
  BindCardAskFamily();
  BindDeviceFeaturesFamily();
  BindFileAskFamilies();
  WireRelayGrants();
  group_links_ = std::make_unique<GroupInviteLinkWorkflow>(*group_roster_, invite_links_, *group_membership_,
                                                           *group_messaging_, *identity_);
  BindGroupLinkJoinFamily();
  BuildGroupAssets();
  // The account locker (OwnAccount's; what it keeps of groups, cards and grants is ours: LockerSources). The account's
  // devices keep one address book: a write here nudges the others; a nudge from one syncs here.
  own_account_.OpenLocker(*identity_, *contacts_, backend_data_dir_);
  mesh_messaging_->SetOnSiblingNotice([this]() { own_account_.PublishAccountLockerSoon(); });
  own_account_.WireDeviceJoined(); // a device just joined our list: our contacts hear, the locker is read
  WireMyRelaysHooks();
  own_account_.WireOwnCardRecovery();
  own_account_.CheckDeviceFeaturesSoon(); // our card states this device's bits, or they are put right
  NotifyMessagingBuilt();
  actions_ =
      std::make_unique<ContactActionDispatcher>(*inbox_, *contacts_, *identity_, *store_, group_membership_.get(),
                                                Registration(), mesh_messaging_.get(), &relays_.Directory());
  group_invite_gate_->SetInboundPolicy(policy_.group_invite_policy);
  group_membership_->SetInboundPolicy(policy_.group_invite_policy);
  NotifyPolicyPrefs(policy_);
  groups_open_.store(true); // Initialize's build, and a bring-up's after a discarded one dropped them
}

Roe<void> ConversationsHub::BuildLocalMessagingStack() {
  if (shutdown_requested_.load(std::memory_order_acquire)) {
    return Error("shutdown in progress");
  }
  WireRelayAuthSigner();
  // Initialize built the stack; keep it — workers and timers may already hold it. Build again only
  // after a discarded bring-up dropped it.
  if (!mesh_messaging_) {
    BuildMessagingObjects();
  }
  // The session books the contacts' endpoints with delivery (and the mesh's admission follows).
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnLocalStackReady();
  }
  // The router exists with messaging, agent or not: a send to a person needs no agent.
  if (!router_) {
    router_ = MakeRouter();
  }
  if (shutdown_requested_.load(std::memory_order_acquire)) {
    DiscardMessagingBringUp();
    return Error("shutdown in progress");
  }
  return {};
}

Roe<void> ConversationsHub::AttachAmpMessagingStack() {
  if (shutdown_requested_.load(std::memory_order_acquire)) {
    return Error("shutdown in progress");
  }
  if (!NetworkRuns()) {
    return {};
  }
  if (!mesh_messaging_) {
    return Error("local messaging stack not built");
  }

  // The network's transports on the running mesh (its node's ports are new at each attach, since a rewire detaches the
  // ports of the last one; the transports move onto them before the old ones go).
  const auto worker = [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); };
  ReleaseTransportHolders(); // the attach replaces the transports: nothing of ours may keep the old ones
  // Keep the same MeshDeliveryOrchestrator instance — timers / SyncInbox workers may already
  // hold `this`. Recreating here caused "mutex lock failed: Invalid argument" + segfault.
  if (!mesh_messaging_->AttachAmpTransports(worker)) {
    log().warning << "AttachAmpMessagingStack: no ports on the mesh (not wired)";
    return {};
  }
  relays_.NodeRelays().SetOnMail([this]() {
    // A node relay's watch: mail is waiting there. Polled now, as on a wake (off the mesh's lane).
    AppRuntime::PostWorkerNormal([this]() {
      if (!shutdown_requested_.load(std::memory_order_acquire) && mesh_messaging_) {
        mesh_messaging_->SyncInboxFromWake(true);
      }
    });
  });
  // Our node relays on the same node: the relay's protocol, the mesh's full reach and no disclosure gate.
  relays_.NodeRelays().AttachMesh(mesh_messaging_->Network().RelayLinks(), worker);
  WireOurRelays(); // their inboxes and registrations join ours
  WireAttachmentDownloads();
  // Same orchestrator, now with Amp transports: what rides the hub keeps what it built on it (rebuilding
  // the call sessions here abandoned a call already ringing over the relay).
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnMeshAttached(); // the mesh objects, the contacts' and the directory's endpoints follow
  }
  if (shutdown_requested_.load(std::memory_order_acquire)) {
    DiscardMessagingBringUp();
    return Error("shutdown in progress");
  }
  return {};
}

Roe<void> ConversationsHub::EnsureMessagingReady() {
  logging::StartupPhase phase("ConversationsHub::EnsureMessagingReady");
  if (shutdown_requested_.load(std::memory_order_acquire) || AppRuntime::IsShuttingDown()) {
    return Error("shutdown in progress");
  }
  if (!initialized_) {
    return AppError::Pin(Err::Pin::Required, "Messaging hub not initialized");
  }
  if (messaging_ready_) {
    // The session brings the mesh up unless a bring-up is under way or done (a mesh ready was brought up).
    if (HubLifecycleListener* listener = Listener()) {
      listener->BringUpMesh();
    }
    return {};
  }
  if (secrets_ == nullptr || !secrets_->IsUnlocked()) {
    return AppError::Pin(Err::Pin::Required, "Profile vault is locked");
  }
  // The chat store opened with the data key (its ladder ran then): the first reads of it are here, after
  // unlock. One that could not be opened (newer than this build, a failed upgrade) stops messaging here.
  {
    logging::StartupPhase reconcile_phase("ConversationsHub::ReconcileOutbox");
    if (auto reconciled = store_->ReconcileOutbox(); !reconciled) {
      return reconciled.error();
    }
  }
  if (!kept_cards_loaded_) {
    account_keys_->LoadKeptCards();
    kept_cards_loaded_ = true;
  }
  if (auto identity = identity_->LoadOrCreate(); !identity) {
    return identity.error();
  } else {
    // Dogfood: seed LocalIdentity.initiation_floor from AppConfig when identity is still 0.
    if (identity->initiation_floor == 0 && config_.initiation_floor > 0) {
      LocalIdentity updated = *identity;
      updated.initiation_floor = config_.initiation_floor;
      if (auto saved = identity_->Update(updated); !saved) {
        return saved.error();
      }
    }
  }

  // Interactive-ready = local stack only. Mesh (incl. Node reachability probe) is async.
  if (auto built = BuildLocalMessagingStack(); !built) {
    return built.error();
  }
  if (shutdown_requested_.load(std::memory_order_acquire)) {
    DiscardMessagingBringUp();
    return Error("shutdown in progress");
  }

  // Our card back into the chat store's kept cards after a reset of it (it stays beside the identity), before anything
  // reads them.
  mesh_messaging_->OwnAccountCards().Reconcile(util::NowUnixMs());
  // Before the first poll: a restored device refuses cards older than the ones it knew.
  own_account_.ApplyRestoredCardFloors();
  // What was still queued when the app stopped shows queued from the first frame; it goes at the first sync.
  mesh_messaging_->PrimeQueuedResume();
  messaging_ready_ = true;
  mesh_ready_ = false;
  StartCoordinatorTimers();
  NotifyMessagingReady();
  if (HubLifecycleListener* listener = Listener()) {
    listener->BringUpMesh(); // off the critical path: the session's worker
  }
  AppRuntime::PostWorkerNormal([this]() {
    ResumeGroupRosterChecks();
    own_account_.ApplyRestoredGrantsThenAnnounce(); // the restored phone's first sends carry its grants
  });
  SweepRelayGrantsSoon(); // the cutover's too: contacts and members from before relay grants get grants on first run
  RefreshStaleContactProfiles();
  return {};
}

void ConversationsHub::BindAgentInbound(AgentInboundPorts ports) {
  agent_inbound_ = std::move(ports);
  // In place: the router keeps its callbacks, and an unbound agent (teardown, profile reset) leaves
  // it no ports into the old agent session.
  if (router_) {
    router_->SetAgent(agent_inbound_);
  } else if (mesh_messaging_) {
    router_ = MakeRouter();
  }
}

std::unique_ptr<MessageRouter> ConversationsHub::MakeRouter() {
  auto router = std::make_unique<MessageRouter>(*inbox_, *mesh_messaging_, agent_inbound_, *store_);
  // "Don't ask again" for sharing with the AI is kept per chat in the thread prefs.
  router->SetSharedAiConfirmedPort([this](const std::string& thread_id) {
    if (!thread_prefs_) {
      return false;
    }
    auto prefs = thread_prefs_->Get(thread_id);
    return prefs && prefs->share_ai_confirmed;
  });
  return router;
}

void ConversationsHub::BindSecrets(ProfileSecretsEngine& secrets) {
  secrets_ = &secrets;
}

std::vector<GroupInviteGate::InviteInSession> ConversationsHub::GroupInvitesInSession(
    const std::string& session_id) const {
  if (!group_invite_gate_) {
    return {};
  }
  return group_invite_gate_->InvitesInSession(session_id, util::NowUnixMs());
}

std::string ConversationsHub::KeptCardNickname(const std::string& account_id) {
  return known_people_.KeptCardNickname(account_id);
}

PeerSigningKeyStore& ConversationsHub::SigningKeys() {
  return signing_key_store_;
}

void ConversationsHub::TickMesh() {
  if (!messaging_ready_) {
    return;
  }
  // Mesh UDP drain is MeshHost's MeshPumpThread (on datagrams and the mesh's own deadlines). Policy stays on the 1s timer.
  // The DHT ticks on the io lane (MeshHost's io tick), never from here: that waited for the lane's turn.
  if (mesh_messaging_) {
    mesh_messaging_->TickMesh();
  }
  // The session's mesh policy (the directory, a phone's listen, the LAN announcement, the reachability banner).
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnMeshTick();
  }
}

namespace {

constexpr auto kHubPolicyTimerInterval = std::chrono::seconds(1);

} // namespace

void ConversationsHub::StartCoordinatorTimers() {
  if (hub_policy_timer_id_ == 0) {
    hub_policy_timer_id_ = AppRuntime::ScheduleCoordinatorRepeating(kHubPolicyTimerInterval, [this]() { TickMesh(); });
  }
  if (relay_grant_timer_id_ == 0) {
    relay_grant_timer_id_ = AppRuntime::ScheduleCoordinatorRepeating(
        std::chrono::milliseconds(kRelayGrantSweepIntervalMs), [this]() { SweepRelayGrantsSoon(); });
  }
  if (relay_registration_timer_id_ == 0) {
    // Our other relays: registered once the preferred one is, again for a newer card or near the expiry.
    relay_registration_timer_id_ = AppRuntime::ScheduleCoordinatorRepeating(
        std::chrono::milliseconds(kRelayRegistrationCheckIntervalMs), [this]() { RegisterOnOtherRelaysSoon(); });
    RegisterOnOtherRelaysSoon();
  }
  // The session's own (the renewal of the org's AI service token).
  if (HubLifecycleListener* listener = Listener()) {
    listener->StartSessionTimers();
  }
  if (locker_sync_timer_id_ == 0) {
    // What another device of the account changed (a contact removed, a remark) arrives through the locker.
    locker_sync_timer_id_ = AppRuntime::ScheduleCoordinatorRepeating(
        std::chrono::milliseconds(kLockerSyncIntervalMs), [this]() { own_account_.PublishAccountLockerSoon(); });
  }
  // Relay poll must not depend on ChatController::WireMessagingBindings (can skip if UI
  // wiring races unlock). Own the sync handler here as soon as messaging is ready.
  BackgroundSyncScheduler::Instance().SetSyncHandler([this](bool force) {
    const bool urgent_wake = BackgroundSyncScheduler::Instance().ConsumeUrgentWake();
    if (urgent_wake && on_participant_wake_) {
      AppRuntime::PostUI([this]() {
        if (on_participant_wake_) {
          on_participant_wake_();
        }
      });
    }
    if (mesh_messaging_) {
      mesh_messaging_->SyncInboxFromWake(force);
    }
  });
  BackgroundSyncScheduler::Instance().RequestWakeSync();
}

void ConversationsHub::StopCoordinatorTimers() {
  if (relay_grant_timer_id_ != 0) {
    AppRuntime::CancelCoordinatorTimer(relay_grant_timer_id_);
    relay_grant_timer_id_ = 0;
  }
  if (relay_registration_timer_id_ != 0) {
    AppRuntime::CancelCoordinatorTimer(relay_registration_timer_id_);
    relay_registration_timer_id_ = 0;
  }
  if (HubLifecycleListener* listener = Listener()) {
    listener->StopSessionTimers();
  }
  if (locker_sync_timer_id_ != 0) {
    AppRuntime::CancelCoordinatorTimer(locker_sync_timer_id_);
    locker_sync_timer_id_ = 0;
  }
  if (hub_policy_timer_id_ != 0) {
    AppRuntime::CancelCoordinatorTimer(hub_policy_timer_id_);
    hub_policy_timer_id_ = 0;
  }
  BackgroundSyncScheduler::Instance().SetSyncHandler(nullptr);
}

bool ConversationsHub::IsHelpNetworkEnabled() const {
  return MeshRoleOf(EffectiveMeshConfig(config_.mesh, host_.mobile)) == MeshRole::Node;
}

void ConversationsHub::OnRelayPollChanged(const MeshDeliveryOrchestrator::RelayPollState health) {
  if (health == MeshDeliveryOrchestrator::RelayPollState::Ok) {
    relays_.PostRelayRegistrationSignal(RelayRegistrationSignal::PollOk); // the relay knows us (again)
  }
  link_status_.OnRelayHealth(health);
}

void ConversationsHub::SetOnStoredAttachmentsChanged(std::function<void()> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_stored_attachments_changed_ = std::move(callback);
}

void ConversationsHub::SetOnGridThumbnailReady(
    std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash)> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_grid_thumbnail_ready_ = std::move(callback);
}

void ConversationsHub::SetOnAttachmentProgress(
    std::function<void(const std::map<std::string, int>& percents)> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_attachment_progress_ = std::move(callback);
}

int ConversationsHub::AttachmentProgressForKey(const std::string& key) const {
  return attachment_downloads_ ? attachment_downloads_->ProgressPercentForKey(key) : -1;
}

void ConversationsHub::SetOnChatPreviewDone(
    std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash, bool made)> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_chat_preview_done_ = std::move(callback);
}

void ConversationsHub::SetOnPeerIconsChanged(std::function<void()> callback) {
  on_peer_icons_changed_ = std::move(callback);
}

void ConversationsHub::NotifyPeerIconsChanged() {
  if (on_peer_icons_changed_) {
    on_peer_icons_changed_();
  }
}

std::string ConversationsHub::ContactIconLocalPath(const Contact& contact) {
  return known_people_.ContactIconLocalPath(contact);
}

std::string ConversationsHub::IdentityIconLocalPath(const std::string& identity) {
  if (identity.empty() || !contacts_) {
    return {};
  }
  // Ours: our own photo (OwnAccount's); anyone else's: the contact's, from the address book (KnownPeople's).
  if (std::string own = own_account_.OwnIconLocalPath(identity); !own.empty()) {
    return own;
  }
  return known_people_.IdentityIconLocalPath(identity);
}

void ConversationsHub::EnsureDirectoryHitIconCached(const core::DirectoryHit& hit) {
  known_people_.EnsureDirectoryHitIconCached(hit);
}

void ConversationsHub::EnsureContactIconCached(const Contact& contact) {
  known_people_.EnsureContactIconCached(contact);
}

void ConversationsHub::RefreshContactProfileIfStale(const std::string& contact_id, const bool force) {
  known_people_.RefreshContactProfileIfStale(contact_id, force);
}

ContactRelayView ConversationsHub::ContactRelay(const Contact& contact) {
  return known_people_.ContactRelay(contact);
}

bool ConversationsHub::RefreshContact(const std::string& contact_id,
                                      std::function<void(const ContactRefreshResult&)> done) {
  return known_people_.RefreshContact(contact_id, std::move(done));
}

void ConversationsHub::RefreshStaleContactProfiles() {
  known_people_.RefreshStaleContactProfiles();
}

ProfileIdentityView ConversationsHub::LoadProfileIdentityView() {
  return own_account_.LoadProfileIdentityView();
}

Roe<void> ConversationsHub::SaveProfileNickname(const std::string& nickname) {
  return own_account_.SaveProfileNickname(nickname);
}

Roe<RegistrationJob> ConversationsHub::BeginRegistration(const std::string& nickname) {
  return registrations_.BeginRegistration(nickname);
}

Roe<RegistrationResult> ConversationsHub::RunRegistration(const RegistrationJob& job) {
  return ProviderRegistrations::RunRegistration(job);
}

Roe<void> ConversationsHub::FinishRegistration(const RegistrationResult& result, const std::string& account_id) {
  return registrations_.FinishRegistration(result, account_id);
}

Roe<void> ConversationsHub::RegisterIdentity(const std::string& nickname) {
  return registrations_.RegisterIdentity(nickname);
}

Roe<void> ConversationsHub::RestoreFromRecoveryPhrase(const SecretText& phrase, const SecretText& pin,
                                                      const std::vector<std::string>& saved_copies) {
  return own_account_.RestoreFromRecoveryPhrase(phrase, pin, saved_copies);
}

void ConversationsHub::TakeLockerGrants(const std::vector<AccountStateGrant>& grants, const bool look_up_keys) {
  if (grants.empty() || !mesh_messaging_ || shutdown_requested_.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<RelayGrant> taken;
  taken.reserve(grants.size());
  for (const AccountStateGrant& grant : grants) {
    // A row a newer app wrote, or a broken one, is none; the rest are checked when taken.
    if (auto read = RelayGrantFromLocker(grant)) {
      taken.push_back(std::move(*read));
    }
  }
  mesh_messaging_->RelayGrants().TakeFromLocker(taken, look_up_keys);
}

void ConversationsHub::PublishAccountLockerSoon() {
  own_account_.PublishAccountLockerSoon();
}

void ConversationsHub::ResumeGroupRosterChecks() {
  if (!IsMessagingReady() || !group_membership_ || !group_roster_ ||
      shutdown_requested_.load(std::memory_order_acquire)) {
    return;
  }
  if (const std::shared_ptr<GroupAssets> pictures = GroupPictures()) {
    pictures->Start();
  }
  // A dissolve or a refusal that did not get sent (the app quit, or messaging was down) goes now.
  group_membership_->ResumePendingGroupSends();
  // Changes held for a group we own (they arrived while we were away, or before a fold went out).
  group_membership_->FoldHeldChanges();
  for (const AccountStateGroup& group : own_account_.TakeRestoredGroups()) {
    if (group.left || group.dissolved) {
      continue; // a group the account is out of, or one that ended: nothing to bring back
    }
    if (auto recreated = group_membership_->RestoreGroup(group); !recreated) {
      log().warning << "Group not restored group=" << group.group_id << ": " << recreated.error().message;
    }
  }
  // At every start too: the locker catches up with what changed while it was off.
  own_account_.PublishAccountLockerSoon();
  // Every group still checking its members (just restored, or the app quit mid-check) asks again.
  auto ids = group_roster_->ListGroupIds();
  if (!ids) {
    return;
  }
  for (const std::string& group_id : *ids) {
    auto metadata = group_roster_->LoadMetadata(group_id);
    if (metadata && *metadata && (*metadata)->sync_state == GroupSyncState::Checking) {
      if (auto asked = group_membership_->StartRosterCheck(group_id); !asked) {
        log().warning << "Roster check not started group=" << group_id << ": " << asked.error().message;
      }
    }
  }
}

Roe<void> ConversationsHub::UploadProfileIcon(const PreparedProfileIcon& prepared) {
  return own_account_.UploadProfileIcon(prepared);
}

Roe<void> ConversationsHub::ClearProfileIcon() {
  return own_account_.ClearProfileIcon();
}

namespace {

/** The sender-side "too big" error: names the limit, in the words people read. */
Error AttachmentTooLargeError(const uint64_t max_bytes) {
  return AppError::Blob(Err::Blob::TooLarge, "Attachment over the size limit")
      .WithUser(Localized("chat.attachment.too_large", {{"limit", FormatAttachmentLimit(max_bytes)}}));
}

} // namespace

Roe<BlobQuotaRecoveryPlan> ConversationsHub::PlanRelayQuotaRecovery(const Error& quota_error) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  if (!IsMessagingReady()) {
    return AppError::Pin(Err::Pin::Required, "Unlock profile PIN to manage relay blob storage");
  }
  const std::shared_ptr<IBlobClient> blob = BlobClient();
  if (!blob) {
    return Error("Blob client not configured");
  }
  auto identity = Identity().Get();
  if (!identity) {
    return identity.error();
  }
  if (!identity->registered || identity->account_id.empty()) {
    return Error("Register on the network before using relay blob storage");
  }
  if (!IsRelayFileQuotaError(quota_error)) {
    // `cdn/` holds the profile photo alone, under its own limit: nothing there for this device to free.
    return quota_error;
  }
  // An attachment found the files relay full: free the oldest sent files until this one fits.
  return PlanOldestRelayFileDeletion(*blob, identity->account_id, AttachmentQuotaNeededBytes(quota_error));
}

Roe<void> ConversationsHub::DeleteMessageForEveryone(const std::string& thread_id, const std::string& message_id) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  auto thread = Store().GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread || (*thread)->kind == ThreadKind::Ai) {
    return Error("Delete for everyone is only for chats");
  }
  auto found = Store().GetMessage(thread_id, message_id);
  if (!found) {
    return found.error();
  }
  if (!found->has_value()) {
    return Error("Message not found");
  }
  if ((*found)->content_type == ChatContentType::Deleted) {
    return {};
  }
  if (!CanDeleteForEveryone(**found)) {
    return Error("Only your own sent messages can be deleted for everyone");
  }
  const ThreadMessage original = **found;
  // A resend still queued for it must not go out after the retract.
  MeshMessaging().CancelPendingSend(message_id);
  if (auto sent = MeshMessaging().SendRetract(thread_id, message_id); !sent) {
    return sent.error();
  }
  if (auto deleted = Inbox().DeleteMessageForMe(thread_id, message_id); !deleted) {
    return deleted.error();
  }
  // Done for everyone once retracted and deleted here; the server copy is a separate, best-effort step.
  DeleteUploadedCopy(original);
  return {};
}

Roe<ThreadMessage> ConversationsHub::EditMessage(const std::string& thread_id, const std::string& message_id,
                                                 const std::string& new_text, const int64_t tapped_at_ms) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  auto thread = Store().GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return Error("Thread not found");
  }
  auto found = Store().GetMessage(thread_id, message_id);
  if (!found) {
    return found.error();
  }
  if (!found->has_value()) {
    return Error("Message not found");
  }
  ThreadMessage target = **found;
  target.thread_id = thread_id;
  // Checked (an edit too long for one payload is refused here, before anything is stored), sent, applied here.
  auto edited = EditOwnMessage(
      Store(), target, (*thread)->kind, new_text, tapped_at_ms, util::GenerateUuid(),
      [this, &thread_id, &target](const std::string& edit_id, const std::string& text, const int64_t sent_at_ms) {
        return MeshMessaging().SendEdit(thread_id, target.id, text, edit_id, sent_at_ms);
      },
      [this](const std::string& unsent_id) { MeshMessaging().CancelPendingSend(unsent_id); });
  if (!edited) {
    return edited.error();
  }
  if (edited->unchanged) {
    return edited->row;
  }
  if (edited->stored_unsent) {
    log().warning << "edit stored but not sent (the message shows the red mark)";
  }
  Inbox().AfterMessageEdited(thread_id, target, edited->row);
  return edited->row;
}

void ConversationsHub::ResendMessageAsync(const std::string& thread_id, const std::string& message_id,
                                          std::function<void(Roe<StoredResendAnswer>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<StoredResendAnswer> answer) {
    if (on_done) {
      on_done(std::move(answer));
    }
  };
  if (!IsInitialized() || !mesh_messaging_) {
    finish(Error("Messaging hub not initialized"));
    return;
  }
  {
    std::lock_guard lock(tap_resends_mu_);
    if (!tap_resends_.insert(message_id).second) {
      finish(StoredResendAnswer::StillTrying);
      return;
    }
  }
  // Off the UI thread: our files may be listed on the relay, and the copies are sealed again.
  auto body = [this, thread_id, message_id, finish = std::move(finish)]() {
    Roe<StoredResendAnswer> answer = [&]() -> Roe<StoredResendAnswer> {
      auto row = Store().GetMessage(thread_id, message_id);
      if (!row) {
        return row.error();
      }
      if (!*row) {
        return Error("Message not found");
      }
      if ((*row)->content_type == ChatContentType::Attachment && !MeshMessaging().SendStartedMs(message_id)) {
        std::optional<RelayFileListResult> ours;
        const std::shared_ptr<IBlobClient> blob = BlobClient();
        auto identity = Identity().Get();
        if (blob && identity && identity->registered && !identity->account_id.empty()) {
          if (auto listed = blob->FileList(identity->account_id, "complete")) {
            ours = std::move(*listed);
          } else {
            log().info << "own relay files not listed before a resend: " << listed.error().message;
          }
        }
        if (SentRelayFileGone((*row)->payload_json, (*row)->timestamp, util::NowUnixMs(), ours ? &*ours : nullptr)) {
          log().info << "not sent again: its file is no longer on the server message_id=" << message_id;
          return StoredResendAnswer::AttachmentGone;
        }
      }
      auto sent = MeshMessaging().ResendStoredMessage(thread_id, message_id);
      if (!sent) {
        return sent.error();
      }
      return *sent ? StoredResendAnswer::Sent : StoredResendAnswer::StillTrying;
    }();
    {
      std::lock_guard lock(tap_resends_mu_);
      tap_resends_.erase(message_id);
    }
    finish(std::move(answer));
  };
  if (AppRuntime::IsRunning()) {
    AppRuntime::PostWorkerNormal(std::move(body));
  } else {
    body();
  }
}

Roe<ThreadMessage> ConversationsHub::ResendEdit(const std::string& thread_id, const std::string& message_id) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  auto resent = ResendOwnEdit(
      Store(), thread_id, message_id, util::GenerateUuid(),
      [this, &thread_id, &message_id](const std::string& edit_id, const std::string& text, const int64_t sent_at_ms) {
        return MeshMessaging().SendEdit(thread_id, message_id, text, edit_id, sent_at_ms);
      },
      [this](const std::string& unsent_id) { MeshMessaging().CancelPendingSend(unsent_id); });
  if (!resent) {
    return resent.error();
  }
  if (resent->stored_unsent) {
    log().warning << "resent edit stored but not sent";
  }
  if (!resent->unsent_removed) {
    log().warning << "resent edit: the unsent edit row was not removed";
  }
  return resent->edit_row;
}

void ConversationsHub::DeleteUploadedCopy(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::Attachment) {
    return;
  }
  auto fields = ChatPayloadCodec::DecodeAttachmentJson(message.payload_json);
  if (!fields) {
    return;
  }
  const auto node_store = [this](const RelayId& relay_id) { return OurNodeStore(relay_id); };
  // Version 2: our holds go with it, by blob id (FD010), and a re-share made for an asker.
  ReleaseNodeHolds(node_store, *fields);
  const std::shared_ptr<IBlobClient> blob = BlobClient();
  auto identity = Identity().Get();
  const std::string account = identity ? identity->account_id : std::string();
  if (std::optional<FileOffer> reshare = file_ask_answerer_ ? file_ask_answerer_->Forget(message.id) : std::nullopt) {
    if (auto relay_id = RelayId::Parse(reshare->relay_id); relay_id && fields->IsVersion2()) {
      ContentRef held = *fields;
      held.holders = {*relay_id};
      ReleaseNodeHolds(node_store, held);
    } else if (!reshare->url.empty() && blob && !account.empty()) {
      (void)DeleteRelayFileCopy(*blob, account, reshare->url);
    }
  }
  if (fields->url.empty() || !blob || account.empty()) {
    return; // sent peer-direct or to a node alone: nothing on the HTTPS relay
  }
  if (auto removed = DeleteRelayFileCopy(*blob, account, fields->url); !removed) {
    // The copy expires on its own (7 days); the detail names the blob id, never the link.
    log().warning << "uploaded copy not deleted: " << AppError::Log(removed.error());
  }
}

Roe<RelayFilesOfOurs> ConversationsHub::OurRelayFiles(const std::vector<std::string>& blob_ids,
                                                      const Error& quota_error) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  const std::shared_ptr<IBlobClient> blob = BlobClient();
  const std::string account = OwnAccountId();
  if (!blob || account.empty()) {
    return Error("Blob client not configured");
  }
  // Read beside the client the list is asked of: another relay may be preferred by the time it answers.
  const std::string relay_base = relays_.Registration()->BaseUrl();
  auto listed = blob->FileList(account, "complete");
  if (!listed) {
    return listed.error();
  }
  RelayFilesAsked asked{.relay_base = relay_base,
                        .listed = std::move(*listed),
                        .blob_ids = blob_ids,
                        .needed_bytes = AttachmentQuotaNeededBytes(quota_error)};
  if (file_ask_answerer_) {
    asked.placed_again = file_ask_answerer_->PlacedOnHttps();
  }
  asked.holds = [content = Content()](const std::vector<uint8_t>& content_hash) {
    return content && AttachmentLocalBytes(*content, content_hash) > 0;
  };
  asked.speaks_for = [this](const std::string& device) { return own_account_.SpeaksFor(device); };
  return AttachmentFetchWorkflow::OurRelayFiles(Store(), asked, util::NowUnixMs());
}

Roe<void> ConversationsHub::DeleteRelayFileById(const std::string& blob_id) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  if (!IsMessagingReady()) {
    return AppError::Pin(Err::Pin::Required, "Unlock profile PIN to manage relay blob storage");
  }
  const std::shared_ptr<IBlobClient> blob = BlobClient();
  if (!blob) {
    return Error("Blob client not configured");
  }
  auto identity = Identity().Get();
  if (!identity) {
    return identity.error();
  }
  if (!identity->registered || identity->account_id.empty()) {
    return Error("Register on the network before using relay blob storage");
  }
  if (auto deleted = DeleteRelayFile(*blob, identity->account_id, blob_id); !deleted) {
    return deleted;
  }
  // The file's node holds go with its HTTPS copy (FD010): the messages that name it are read from their rows.
  const auto node_store = [this](const RelayId& relay_id) { return OurNodeStore(relay_id); };
  for (const ContentRef& held : Attachments().OurHeldFilesWithRelayCopy(Store(), blob_id)) {
    ReleaseNodeHolds(node_store, held);
  }
  return {};
}

AttachmentLimits ConversationsHub::CurrentAttachmentLimits() const {
  return DefaultAttachmentLimits();
}

void ConversationsHub::SetOnBlobSpaceWarning(std::function<void(int percent)> callback) {
  std::lock_guard lock(blob_space_mutex_);
  on_blob_space_warning_ = std::move(callback);
}

void ConversationsHub::SetOnRelayRegistrationSignal(std::function<void(RelayRegistrationSignal)> callback) {
  relays_.SetOnRelayRegistrationSignal(std::move(callback));
}

void ConversationsHub::InvalidateRelayRegistrationSignals() {
  relays_.InvalidateRelayRegistrationSignals();
}

void ConversationsHub::CheckBlobSpace(const bool after_quota_error) {
  const std::shared_ptr<IBlobClient> blob = BlobClient();
  if (!blob_space_monitor_.ShouldCheck(util::MonotonicNowMs(), after_quota_error) || !blob) {
    return;
  }
  auto identity = Identity().Get();
  if (!identity || !identity->registered || identity->account_id.empty()) {
    return;
  }
  // Attachments live on the files relay: its byte quota is the space that fills.
  auto listed = blob->FileList(identity->account_id, "");
  if (!listed) {
    return;
  }
  const AttachmentLimits limits = CurrentAttachmentLimits();
  const int percent = BlobSpaceUsedPercent(
      BlobSpaceUse{.bytes_used = listed->usage.bytes_used, .quota_bytes = listed->usage.quota_bytes});
  if (blob_space_monitor_.NextWarning(percent, limits) == 0) {
    return;
  }
  std::function<void(int)> callback;
  {
    std::lock_guard lock(blob_space_mutex_);
    callback = on_blob_space_warning_;
  }
  if (callback) {
    AppRuntime::PostUI([callback = std::move(callback), percent]() { callback(percent); });
  }
}

Roe<Thread> ConversationsHub::AttachmentTargetThread(const std::string& thread_id) {
  if (!IsInitialized()) {
    return Error("Messaging hub not initialized");
  }
  if (!IsMessagingReady()) {
    return AppError::Pin(Err::Pin::Required, "Unlock profile PIN to send attachments");
  }
  if (!BlobClient()) {
    return Error("Blob client not configured");
  }
  if (thread_id.empty()) {
    return Error("No active thread");
  }
  auto thread = Store().GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return Error("Thread not found");
  }
  if ((*thread)->kind == ThreadKind::Ai) {
    return Error("Attachments are not supported in assistant threads");
  }
  if ((*thread)->kind != ThreadKind::Direct && (*thread)->kind != ThreadKind::Group) {
    return Error("Attachments are not supported in this thread");
  }
  return **thread;
}

std::shared_ptr<NodeRelayStore> ConversationsHub::OurNodeStore(const RelayId& relay_id) {
  auto reach = relays_.NodeRelays().StoreReachOf(relay_id);
  if (!reach) {
    return nullptr;
  }
  return std::make_shared<NodeRelayStore>(NodeRelayStore::Parts{.relay_id = reach->relay_id,
                                                                .transport = std::move(reach->transport),
                                                                .audience = std::move(reach->audience),
                                                                .opener = std::move(reach->opener),
                                                                .account_id = std::move(reach->account_id),
                                                                .sign = std::move(reach->sign),
                                                                .now_ms = []() { return util::NowUnixMs(); }});
}

std::shared_ptr<NodeRelayStore> ConversationsHub::StoreAt(const RelayId& relay_id) {
  auto reach = relays_.StoreReachOf(relay_id);
  if (!reach) {
    return nullptr;
  }
  return std::make_shared<NodeRelayStore>(NodeRelayStore::Parts{.relay_id = reach->relay_id,
                                                                .transport = std::move(reach->transport),
                                                                .audience = std::move(reach->audience),
                                                                .opener = std::move(reach->opener),
                                                                .https = std::move(reach->https),
                                                                .account_id = std::move(reach->account_id),
                                                                .sign = std::move(reach->sign),
                                                                .now_ms = []() { return util::NowUnixMs(); }});
}

void ConversationsHub::BuildGroupAssets() {
  if (group_asset_store_ == nullptr) {
    return;
  }
  GroupMembershipWorkflow& groups = *group_membership_;
  auto pictures = std::make_shared<GroupAssets>(
      *group_asset_store_,
      GroupAssets::Ports{
          .relays =
              [this]() {
                std::vector<GroupAssets::Relay> relays;
                for (const RelayAccess::StoreRelay& relay : relays_.StoreRelays()) {
                  relays.push_back({.relay_id = relay.relay_id, .ours = relay.ours});
                }
                return relays;
              },
          .store = [this](const RelayId& relay_id) { return StoreAt(relay_id); },
          .groups =
              [roster = group_roster_]() {
                auto ids = roster->ListGroupIds();
                return ids ? std::move(*ids) : std::vector<std::string>{};
              },
          .counted = [&groups](const std::string& group_id) { return groups.PictureOf(group_id); },
          .may_set = [&groups](const std::string& group_id) { return groups.MaySetPicture(group_id); },
          .sign = [&groups](
                      const std::string& group_id, const std::optional<content::SealedPicture>& picture,
                      const std::vector<RelayId>& relays) { return groups.SignPicture(group_id, picture, relays); },
          .changed =
              [this](const std::string& group_id) {
                std::function<void(const std::string&)> changed;
                {
                  std::lock_guard lock(group_picture_mu_);
                  changed = on_group_picture_changed_;
                }
                if (changed) {
                  changed(group_id);
                }
              },
          .post = [](std::function<void()> job) { AppRuntime::PostWorkerNormal(std::move(job)); },
          .later =
              [](const int64_t delay_ms, std::function<void()> job) {
                AppRuntime::ScheduleCoordinatorOneShot(std::chrono::milliseconds(delay_ms), std::move(job));
              },
          .now_ms = []() { return util::NowUnixMs(); },
          .monotonic_ms = []() { return util::MonotonicNowMs(); }});
  groups.SetOnPicture([weak = std::weak_ptr<GroupAssets>(pictures)](const std::string& group_id) {
    if (const std::shared_ptr<GroupAssets> assets = weak.lock()) {
      assets->Follow(group_id);
    }
  });
  std::lock_guard lock(group_picture_mu_);
  group_assets_ = std::move(pictures);
}

void ConversationsHub::DropGroupAssets() {
  std::shared_ptr<GroupAssets> pictures;
  {
    std::lock_guard lock(group_picture_mu_);
    pictures = std::move(group_assets_);
  }
  if (pictures) {
    pictures->Close();
    if (group_membership_) {
      group_membership_->SetOnPicture(nullptr);
    }
  }
}

std::shared_ptr<GroupAssets> ConversationsHub::GroupPictures() const {
  std::lock_guard lock(group_picture_mu_);
  return group_assets_;
}

void ConversationsHub::SetOnGroupPictureChanged(std::function<void(const std::string& group_id)> callback) {
  std::lock_guard lock(group_picture_mu_);
  on_group_picture_changed_ = std::move(callback);
}

void ConversationsHub::SetFileCopies(ChatAttachmentUploadOptions& options, const Thread& thread, const bool large) {
  // Who reads the file: the 1:1 peer, or the group's other members, as the roster has them now.
  std::vector<std::string> readers;
  const std::string own = OwnAccountId();
  if (thread.kind == ThreadKind::Direct) {
    if (thread.peer_identity_kind == "account" && !thread.peer_identity_value.empty()) {
      readers.push_back(thread.peer_identity_value);
    }
  } else if (thread.kind == ThreadKind::Group && thread.group_id && group_roster_ != nullptr) {
    auto members = group_roster_->ListMembers(*thread.group_id);
    if (!members) {
      return; // no roster to judge by: version 1
    }
    for (const GroupRosterMember& member : *members) {
      if (member.member_identity != own) {
        readers.push_back(member.member_identity);
      }
    }
  }
  options.plan = [this, readers, own](const uint64_t blob_length) {
    if (!mesh_messaging_ || shutdown_requested_.load(std::memory_order_acquire)) {
      return FileSendPlan{};
    }
    RecipientRelays& cards = mesh_messaging_->Delivery().Recipients();
    FileSendFacts facts;
    for (const std::string& account : readers) {
      FileReader reader{.reads_v2 = cards.HasFeatures(account, kDeviceFeatureFileRefV2),
                        .asks = cards.HasFeatures(account, kDeviceFeatureFileAsk),
                        .delivery = cards.DeliveryOf(account)};
      for (const AmpRelay& relay : cards.AmpOf(account)) {
        reader.node_relays.push_back(relay.relay_id);
      }
      facts.readers.push_back(std::move(reader));
    }
    facts.own_reads_v2 = cards.HasFeatures(own, kDeviceFeatureFileRefV2);
    facts.our_node_relays = relays_.NodeRelays().StoreRelays();
    facts.usage = [this](const RelayId& relay_id) -> std::optional<StoreUsage> {
      const std::shared_ptr<NodeRelayStore> store = OurNodeStore(relay_id);
      auto usage = store ? store->Usage() : Roe<StoreResult<StoreUsage>>(Error("not reachable"));
      if (!usage || !usage->outcome.ok() || !usage->answer) {
        return std::nullopt;
      }
      return *usage->answer;
    };
    facts.blob_length = blob_length;
    facts.has_https_store = BlobClient() != nullptr;
    facts.now_ms = util::NowUnixMs();
    return PlanFileSend(facts);
  };
  options.node.store = [this](const RelayId& relay_id) { return OurNodeStore(relay_id); };
  options.node.stopping = [this]() { return transfer_lane_.Stopping(); };
  options.node.run_beside = [this, large](std::function<void()> job) {
    if (large && AppRuntime::IsRunning()) {
      transfer_lane_.Post(LargeTransferLane::Direction::NodeUpload, std::move(job));
    } else if (AppRuntime::IsRunning()) {
      AppRuntime::PostWorkerNormal(std::move(job));
    } else {
      job();
    }
  };
}

void ConversationsHub::SendAttachmentAsync(const std::string& thread_id, OutgoingAttachment attachment,
                                           std::function<void(Roe<ThreadMessage>)> on_done,
                                           std::function<bool(uint64_t done, uint64_t total)> progress,
                                           std::shared_ptr<const std::atomic<bool>> cancelled) {
  auto finish = [on_done = std::move(on_done)](Roe<ThreadMessage> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  auto target = AttachmentTargetThread(thread_id);
  if (!target) {
    finish(target.error());
    return;
  }
  Thread active = std::move(*target);

  const AttachmentLimits limits = CurrentAttachmentLimits();
  const uint64_t max_bytes = MaxAttachmentSendBytes(limits, attachment.mime, attachment.image_is_shrunk);
  if (attachment.bytes.size() > max_bytes) {
    finish(AttachmentTooLargeError(max_bytes));
    return;
  }
  if (!attachment_send_limiter_.TryAcquire(util::MonotonicNowMs(), limits.send_max_per_minute)) {
    finish(AppError::Blob(Err::Blob::RateLimited, "Attachment send pace exceeded"));
    return;
  }

  auto store = std::make_shared<OutgoingAttachmentStore>(data_dir_, profile_id_);
  auto job = std::make_shared<AttachmentSendJob>();
  job->thread_id = thread_id;
  job->kind = active.kind;
  job->store = store;
  job->dek = Attachments().CopyDek();
  job->started_ms = util::MonotonicNowMs();
  job->bytes = attachment.bytes.size();
  // The bytes live until the ciphertext is staged on disk (below): the upload streams from that file, and the
  // sent copy in the content store is then rebuilt from it, so a large file is not held twice while it uploads.
  job->plaintext = std::make_shared<const ByteVector>(std::move(attachment.bytes));

  ChatAttachmentUploadOptions upload_opts;
  upload_opts.peer_client = mesh_messaging_ ? mesh_messaging_->PeerBlobClient() : nullptr;
  upload_opts.contacts = contacts_;
  upload_opts.thread = active;
  upload_opts.thread_id = thread_id;
  upload_opts.max_plaintext_bytes = max_bytes;
  upload_opts.progress = LaneAwareProgress(std::move(progress));
  upload_opts.cancelled = std::move(cancelled);
  if (!job->dek.empty() && !profile_id_.empty()) {
    upload_opts.outgoing = store.get(); // staged: a failed send can be resumed without the original file
    upload_opts.dek = job->dek;
    SetFileCopies(upload_opts, active, job->bytes > kMaxDirectAttachmentBytes);
    upload_opts.on_staged = [job](const OutgoingAttachmentRecord& record) {
      job->record_id = record.id;
      job->plaintext.reset();
    };
  }

  // The send keeps the client it starts with, wherever the preferred relay moves meanwhile.
  auto run = [this, job, finish, blob = BlobClient(), name = attachment.filename, mime = attachment.mime,
              upload_opts = std::move(upload_opts)]() mutable {
    UploadChatAttachmentAsync(std::move(blob), Identity(), *job->plaintext, name, mime, std::move(upload_opts),
                              [this, job, finish](Roe<ContentRef> fields) mutable {
                                auto continue_send = [this, job, finish = std::move(finish),
                                                      fields = std::move(fields)]() mutable {
                                  FinishAttachmentSend(job, std::move(fields), finish);
                                };
                                if (AppRuntime::IsRunning()) {
                                  AppRuntime::PostWorkerNormal(std::move(continue_send));
                                } else {
                                  continue_send();
                                }
                              });
  };
  // A large file is encrypted, staged and uploaded on the upload lane, not on a shared worker (minutes).
  if (job->bytes > kMaxDirectAttachmentBytes && AppRuntime::IsRunning()) {
    transfer_lane_.Post(LargeTransferLane::Direction::Upload, std::move(run));
  } else {
    run();
  }
}

void ConversationsHub::ResumeAttachmentAsync(const std::string& thread_id, const std::string& record_id,
                                             std::function<void(Roe<ThreadMessage>)> on_done,
                                             std::function<bool(uint64_t done, uint64_t total)> progress,
                                             std::shared_ptr<const std::atomic<bool>> cancelled) {
  // Never on the caller's thread (the UI's): the record is read, a small file may be pushed straight to the
  // contact, and the upload itself is blocking work. A large file goes to the upload lane.
  auto body = [this, thread_id, record_id, on_done = std::move(on_done), progress = std::move(progress),
               cancelled = std::move(cancelled)]() mutable {
    ResumeAttachmentNow(thread_id, record_id, std::move(on_done), std::move(progress), std::move(cancelled));
  };
  if (AppRuntime::IsRunning()) {
    AppRuntime::PostWorkerNormal(std::move(body));
  } else {
    body();
  }
}

void ConversationsHub::ResumeAttachmentNow(const std::string& thread_id, const std::string& record_id,
                                           std::function<void(Roe<ThreadMessage>)> on_done,
                                           std::function<bool(uint64_t done, uint64_t total)> progress,
                                           std::shared_ptr<const std::atomic<bool>> cancelled) {
  auto finish = [on_done = std::move(on_done)](Roe<ThreadMessage> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  auto target = AttachmentTargetThread(thread_id);
  if (!target) {
    finish(target.error());
    return;
  }
  const ByteVector dek = Attachments().CopyDek();
  if (dek.empty()) {
    // Locked: nothing is wrong with the record, it just cannot be read now. Kept; unlock and retry.
    finish(AppError::Pin(Err::Pin::Required, "Unlock the profile to send the attachment again"));
    return;
  }
  auto store = std::make_shared<OutgoingAttachmentStore>(data_dir_, profile_id_);
  const auto pick_again = [&](const std::string& why) {
    return AppError::Blob(Err::Blob::Expired, why).WithUser(Localized("chat.attachment.pick_again"));
  };
  auto record = store->Load(record_id, dek);
  if (!record) {
    // Only a record that is confirmed gone or damaged is deleted; any other failure leaves it for a later try.
    if (record.error().code == OutgoingAttachmentStore::kLoadGone) {
      finish(pick_again("Outgoing attachment record is gone"));
    } else if (record.error().code == OutgoingAttachmentStore::kLoadDamaged) {
      store->Remove(record_id);
      finish(pick_again("Outgoing attachment record is damaged"));
    } else {
      finish(record.error());
    }
    return;
  }
  if (record->thread_id != thread_id) {
    // A chip left over from another thread: nothing is changed.
    finish(Error(OutgoingAttachmentStore::kWrongThread, "Outgoing attachment belongs to another thread"));
    return;
  }
  if (!record->delivered && !store->HasCipher(record_id)) {
    store->Remove(record_id); // the encrypted copy is confirmed lost: the person picks the file again
    finish(pick_again("Outgoing attachment ciphertext is gone"));
    return;
  }
  auto job = std::make_shared<AttachmentSendJob>();
  job->thread_id = thread_id;
  job->kind = target->kind;
  job->store = store;
  job->record_id = record_id;
  job->dek = dek;
  job->started_ms = util::MonotonicNowMs();
  job->bytes = record->fields.byte_length;

  ChatAttachmentUploadOptions upload_opts;
  upload_opts.peer_client = mesh_messaging_ ? mesh_messaging_->PeerBlobClient() : nullptr;
  upload_opts.contacts = contacts_;
  upload_opts.thread = *target;
  upload_opts.thread_id = thread_id;
  upload_opts.progress = LaneAwareProgress(std::move(progress));
  upload_opts.cancelled = std::move(cancelled);
  upload_opts.outgoing = store.get();
  upload_opts.dek = dek;
  SetFileCopies(upload_opts, *target, job->bytes > kMaxDirectAttachmentBytes);
  auto run = [this, job, finish, blob = BlobClient(), record = std::move(*record),
              upload_opts = std::move(upload_opts)]() mutable {
    ResumeChatAttachmentAsync(std::move(blob), Identity(), record, std::move(upload_opts),
                              [this, job, finish](Roe<ContentRef> fields) mutable {
                                auto continue_send = [this, job, finish = std::move(finish),
                                                      fields = std::move(fields)]() mutable {
                                  FinishAttachmentSend(job, std::move(fields), finish);
                                };
                                if (AppRuntime::IsRunning()) {
                                  AppRuntime::PostWorkerNormal(std::move(continue_send));
                                } else {
                                  continue_send();
                                }
                              });
  };
  if (job->bytes > kMaxDirectAttachmentBytes && AppRuntime::IsRunning()) {
    transfer_lane_.Post(LargeTransferLane::Direction::Upload, std::move(run));
  } else {
    run();
  }
}

std::function<bool(uint64_t done, uint64_t total)> ConversationsHub::LaneAwareProgress(
    std::function<bool(uint64_t done, uint64_t total)> progress) {
  // Shutdown aborts a transfer in flight at its next progress tick.
  return [this, progress = std::move(progress)](const uint64_t done, const uint64_t total) {
    if (transfer_lane_.Stopping()) {
      return false;
    }
    return progress ? progress(done, total) : true;
  };
}

std::vector<OutgoingAttachmentRecord> ConversationsHub::PendingOutgoingAttachments(const std::string& thread_id) {
  const ByteVector dek = Attachments().CopyDek();
  if (dek.empty() || profile_id_.empty() || data_dir_.empty()) {
    return {};
  }
  return OutgoingAttachmentStore(data_dir_, profile_id_).ListForThread(thread_id, dek);
}

std::optional<std::vector<OutgoingAttachmentRecord>> ConversationsHub::PendingOutgoingAttachmentsChecked(
    const std::string& thread_id) {
  const ByteVector dek = Attachments().CopyDek();
  if (dek.empty() || profile_id_.empty() || data_dir_.empty()) {
    return std::nullopt;
  }
  bool complete = true;
  auto found = OutgoingAttachmentStore(data_dir_, profile_id_).ListForThread(thread_id, dek, &complete);
  if (!complete) {
    return std::nullopt;
  }
  return found;
}

void ConversationsHub::DiscardOutgoingAttachment(const std::string& record_id) {
  OutgoingAttachmentStore(data_dir_, profile_id_).Remove(record_id);
}

void ConversationsHub::CleanStaleAttachmentFiles() {
  if (data_dir_.empty()) {
    return;
  }
  OutgoingAttachmentStore(data_dir_, profile_id_).CleanupStale(OutgoingAttachmentStore::kMaxAgeMs);
  CleanIncomingCiphertext(data_dir_); // a download that never finished
  std::error_code picks_ec;
  std::filesystem::remove_all(std::filesystem::path(data_dir_) / "picked", picks_ec); // copies of content:// picks
  (void)WipeAllAttachmentViewCaches(data_dir_); // plaintext views live for a session only: none from the last one
}

void ConversationsHub::FinishAttachmentSend(const std::shared_ptr<AttachmentSendJob>& job, Roe<ContentRef> fields,
                                            const std::function<void(Roe<ThreadMessage>)>& finish) {
  const auto elapsed = [&]() { return util::MonotonicNowMs() - job->started_ms; };
  if (!fields) {
    EmitAttachmentTransferMetric("send", job->bytes, elapsed(), false);
    if (IsBlobQuotaError(fields.error())) {
      CheckBlobSpace(/*after_quota_error=*/true);
    }
    // A full space is answered by the delete-and-retry dialog, which resumes from this staged ciphertext (so it
    // stays); a size the server refuses cannot succeed by retrying. Every other failure keeps it for "Retry".
    const bool keep = !(fields.error().category == static_cast<int32_t>(ErrorCategory::Blob) &&
                        fields.error().code == static_cast<int32_t>(Err::Blob::TooLarge));
    if (!keep && !job->record_id.empty()) {
      job->store->Remove(job->record_id);
    }
    finish(fields.error());
    return;
  }

  SendRelayOptions opts;
  opts.content_type = ChatContentType::Attachment;
  opts.payload_json = ChatPayloadCodec::AttachmentFieldsToJson(*fields);
  const std::string display = fields->filename.empty() ? "Attachment" : fields->filename;

  const ByteVector attachment_dek = Attachments().CopyDek();
  const uint64_t max_receive_bytes = CurrentAttachmentLimits().max_receive_bytes;

  const std::shared_ptr<CasStore> content = content_;
  const auto keep_sent_copy = [&](const ThreadMessage& sent) {
    if (!attachment_dek.empty() && content) {
      if (job->plaintext) {
        (void)CopyAttachmentPlaintext(data_dir_, *content, job->thread_id, *fields, *job->plaintext, attachment_dek,
                                      max_receive_bytes);
        Attachments().MaybeBuildImageThumbnail(job->thread_id, *fields, *job->plaintext); // a large picture we sent
      } else if (!job->record_id.empty()) {
        // A resumed send has no plaintext in memory: it is rebuilt from the staged ciphertext and its key. The
        // ciphertext is moved into Decrypt, which frees it before returning: only the plaintext is held for the copy.
        if (auto cipher = job->store->ReadCipher(job->record_id)) {
          if (auto plain = AttachmentContentCipher::Decrypt(fields->content_key, fields->blob_nonce, std::move(*cipher),
                                                            fields->content_hash)) {
            (void)CopyAttachmentPlaintext(data_dir_, *content, job->thread_id, *fields, *plain, attachment_dek,
                                          max_receive_bytes);
            Attachments().MaybeBuildImageThumbnail(job->thread_id, *fields, *plain);
          }
        }
      }
    }
    Attachments().MaybeBuildPoster(job->thread_id, *fields);
    if (attachment_downloads_) {
      attachment_downloads_->EnqueueFromMessage(job->thread_id, sent);
    }
    if (!fields->url.empty()) {
      CheckBlobSpace(/*after_quota_error=*/false); // went through the server: it holds our copy
    }
    if (!job->record_id.empty()) {
      job->store->Remove(job->record_id); // sent: the staged ciphertext and key are no longer needed
    }
  };

  // Me → Storage may be deleting the same bytes: they are held (without waiting) until the message and the sent copy
  // are written, so a delete running or scanning meanwhile keeps them.
  Attachments().AcquireBytesForSend(job->thread_id, fields->content_hash);
  auto sent = job->kind == ThreadKind::Group ? MeshMessaging().SendGroupMessage(job->thread_id, display, opts)
                                             : MeshMessaging().SendUserMessage(job->thread_id, display, opts);
  if (sent) {
    keep_sent_copy(*sent);
  }
  Attachments().ReleaseBytesForSend(fields->content_hash);
  EmitAttachmentTransferMetric("send", job->bytes, elapsed(), static_cast<bool>(sent));
  finish(std::move(sent));
}

AttachmentFetchWorkflow& ConversationsHub::Attachments() {
  if (!attachment_downloads_) {
    attachment_downloads_ = std::make_unique<AttachmentFetchWorkflow>();
    attachment_downloads_->SetProfileDataDir(data_dir_);
    attachment_downloads_->SetContent(content_);
    attachment_downloads_->SetLimits(CurrentAttachmentLimits());
  }
  return *attachment_downloads_;
}

void ConversationsHub::FeedAttachmentNetwork() {
  if (!attachment_downloads_) {
    return;
  }
  // A desktop is always on Wi-Fi; a phone waits for its first network report (until then large files stay queued).
  const AutoDownloadNetwork network =
      host_.mobile ? attachment_network_.load() : AutoDownloadNetworkOf(NetworkState{}, /*mobile_host=*/false);
  if (network == AutoDownloadNetwork::Unknown) {
    return;
  }
  attachment_downloads_->SetAutoAllowedOnNetwork(
      AutoDownloadAllowedOn(network, policy_.attachment_auto_on_wifi, policy_.attachment_auto_on_cellular));
}

void ConversationsHub::WireAttachmentDownloads() {
  if (!attachment_suppressions_) {
    attachment_suppressions_ = std::make_unique<AttachmentSuppressionStore>(data_dir_);
  } else {
    attachment_suppressions_->SetProfileDir(data_dir_);
  }
  if (!attachment_downloads_) {
    attachment_downloads_ = std::make_unique<AttachmentFetchWorkflow>();
  }
  attachment_downloads_->SetProfileDataDir(data_dir_);
  attachment_downloads_->SetContent(content_);
  attachment_downloads_->SetLimits(CurrentAttachmentLimits());
  attachment_downloads_->SetTransferLane(&transfer_lane_);
  // Automatic downloads wait while a call or a live session is on (TC010); the owner outlives the hub.
  attachment_downloads_->SetBackgroundHold(
      [wait = static_cast<const TransferWait*>(mesh_owner_)] { return wait && wait->AutomaticDownloadsWait(); });
  attachment_downloads_->SetFetchDependencies(&Store(), contacts_, identity_,
                                              mesh_messaging_ ? mesh_messaging_->PeerBlobClient() : nullptr);
  attachment_downloads_->SetSuppressionStore(attachment_suppressions_.get());
  // A version 2 file's holders: read as our account from our own node relays (projects/file-delivery).
  attachment_downloads_->SetNodeStores([this](const RelayId& relay_id) { return OurNodeStore(relay_id); });
  attachment_downloads_->SetDownloadPolicy(EffectiveAttachmentDownloadPolicy(
      policy_.attachment_download_policy, policy_.attachment_auto_on_wifi, policy_.attachment_auto_on_cellular));
  FeedAttachmentNetwork();
  if (host_.mobile && attachment_network_.load() == AutoDownloadNetwork::Unknown &&
      !attachment_network_timer_armed_.exchange(true)) {
    // No network report yet (none may ever come without a mesh): after a while count it as the mobile network,
    // the careful side, so large files show "Download" instead of waiting queued for good. One timer at a time
    // (a rewire keeps the pending one); bound to the hub's run, so Shutdown (or the hub going) makes it a no-op.
    AppRuntime::ScheduleCoordinatorOneShot(std::chrono::seconds(15), attachment_network_lifetime_.Bind([this]() {
      attachment_network_timer_armed_.store(false);
      AutoDownloadNetwork unknown = AutoDownloadNetwork::Unknown;
      if (attachment_network_.compare_exchange_strong(unknown, AutoDownloadNetwork::Mobile)) {
        AppRuntime::PostUI(attachment_network_lifetime_.Bind([this]() { FeedAttachmentNetwork(); }));
      }
    }));
  }
  // Bound to the hub's run: a report still queued when it shuts down (or goes) never reaches it.
  attachment_downloads_->SetOnChanged(
      storage_callbacks_lifetime_.Bind([this](const AttachmentFetchWorkflow::Change& change) {
        if (change.progress_only) {
          // Only percents moved: the open chat redraws the rings of these downloads and nothing else (no messages-changed
          // refresh, no stored-attachments recount).
          std::function<void(const std::map<std::string, int>&)> callback;
          {
            std::lock_guard lock(storage_callbacks_mu_);
            callback = on_attachment_progress_;
          }
          if (callback) {
            callback(change.progress);
          }
          return;
        }
        attachment_change_pending_.store(true);
        if (mesh_messaging_) {
          mesh_messaging_->NotifyMessagesChanged();
        }
        std::function<void()> callback;
        {
          std::lock_guard lock(storage_callbacks_mu_);
          callback = on_stored_attachments_changed_;
        }
        if (callback) {
          AppRuntime::PostUI(storage_callbacks_lifetime_.Bind(std::move(callback)));
        }
      }));
  // A card's file ask changed on this device (asked, or refused): the chat redraws it, as for a download's change. The
  // book is in memory on this device: our other devices learn neither (they fetch when an offer gives a place).
  attachment_downloads_->FileOffers().SetOnAskChanged(storage_callbacks_lifetime_.Bind([this](const AskedMessage&) {
    attachment_change_pending_.store(true);
    if (mesh_messaging_) {
      mesh_messaging_->NotifyMessagesChanged();
    }
  }));
  // A grid cell's thumbnail: only that cell is refreshed (no chat re-render, no recount of the storage lists).
  attachment_downloads_->SetOnGridThumbnailReady(
      storage_callbacks_lifetime_.Bind([this](const std::string& thread_id, const std::vector<uint8_t>& content_hash) {
        std::function<void(const std::string&, const std::vector<uint8_t>&)> callback;
        {
          std::lock_guard lock(storage_callbacks_mu_);
          callback = on_grid_thumbnail_ready_;
        }
        if (callback) {
          callback(thread_id, content_hash);
        }
      }));
  // A chat picture's preview: only the rows showing it are redrawn (no whole-chat re-render).
  attachment_downloads_->SetOnChatPreviewDone(storage_callbacks_lifetime_.Bind(
      [this](const std::string& thread_id, const std::vector<uint8_t>& content_hash, const bool made) {
        std::function<void(const std::string&, const std::vector<uint8_t>&, bool)> callback;
        {
          std::lock_guard lock(storage_callbacks_mu_);
          callback = on_chat_preview_done_;
        }
        if (callback) {
          callback(thread_id, content_hash, made);
        }
      }));
  if (inbox_) {
    inbox_->SetProfileDataDir(data_dir_);
    inbox_->SetAttachmentDownloads(attachment_downloads_.get());
  }
  if (mesh_messaging_) {
    mesh_messaging_->SetAttachmentDownloads(attachment_downloads_.get());
    if (const auto peer_blob = mesh_messaging_->PeerBlobService()) {
      // The receiver's own pace and disk limits apply to what a contact pushes straight to this device too.
      peer_blob->SetPushGate([workflow = attachment_downloads_.get()](const std::string& sender, const uint64_t bytes) {
        return workflow->TryAcceptDirectPush(sender, bytes);
      });
      if (secrets_ != nullptr) {
        secrets_->RegisterDekConsumer(peer_blob.get());
        if (secrets_->IsUnlocked()) {
          (void)secrets_->RedistributeUnlockedDek();
        }
      }
    }
  }
  if (secrets_ != nullptr) {
    secrets_->RegisterDekConsumer(attachment_downloads_.get());
    if (secrets_->IsUnlocked()) {
      (void)secrets_->RedistributeUnlockedDek();
    }
  }
}

void ConversationsHub::RequestAttachmentDownload(const std::string& thread_id, const std::string& message_id) {
  if (!IsInitialized() || thread_id.empty() || message_id.empty()) {
    return;
  }
  Attachments().RequestDownload(thread_id, message_id, Store());
}

void ConversationsHub::CancelAttachmentDownload(const std::string& thread_id, const std::string& message_id) {
  if (!IsInitialized() || thread_id.empty() || message_id.empty()) {
    return;
  }
  auto message = Store().GetMessage(thread_id, message_id);
  if (!message || !*message || (*message)->content_type != ChatContentType::Attachment) {
    return;
  }
  auto fields = ChatPayloadCodec::DecodeAttachmentJson((*message)->payload_json);
  if (!fields) {
    return;
  }
  Attachments().CancelDownload(Attachments().JobKeyFor(thread_id, fields->content_hash));
}

std::vector<StoredAttachmentItem> ConversationsHub::ListStoredAttachments() {
  if (!IsInitialized()) {
    return {};
  }
  return Attachments().ListStoredAttachments(Store());
}

uint64_t ConversationsHub::ReleasableAttachmentBytes(const std::vector<StoredAttachmentRef>& items) {
  if (!IsInitialized()) {
    return 0;
  }
  return Attachments().ReleasableBytes(Store(), items);
}

void ConversationsHub::DeleteLocalAttachments(std::vector<StoredAttachmentRef> items,
                                              std::function<void(StoredAttachmentDeleteResult)> done) {
  if (!IsInitialized()) {
    if (done) {
      done(StoredAttachmentDeleteResult{});
    }
    return;
  }
  Attachments().DeleteLocalAttachments(Store(), std::move(items), std::move(done));
}

uint64_t ConversationsHub::MessageStoreBytes() const {
  return message_store_bytes_ ? message_store_bytes_() : 0;
}

void ConversationsHub::RequestGridThumbnail(const std::string& thread_id, const std::vector<uint8_t>& content_hash,
                                            const std::string& mime, const uint64_t page_generation) {
  if (!IsInitialized()) {
    return;
  }
  Attachments().RequestGridThumbnail(thread_id, content_hash, mime, page_generation);
}

void ConversationsHub::CancelGridThumbnails(const uint64_t page_generation) {
  if (attachment_downloads_) {
    attachment_downloads_->CancelGridThumbnails(page_generation);
  }
}

void ConversationsHub::CancelChatPreviews() {
  if (attachment_downloads_) {
    attachment_downloads_->CancelChatPreviews();
  }
}

std::string ConversationsHub::GridThumbnailPath(const std::string& thread_id,
                                                const std::vector<uint8_t>& content_hash) {
  if (!IsInitialized()) {
    return {};
  }
  return Attachments().GridThumbnailPath(thread_id, content_hash);
}

Roe<void> ConversationsHub::SendChargeRequired(const std::string& peer_identity,
                                               const std::optional<int64_t> floor_minor) {
  if (!IsInitialized() || !IsMessagingReady() || !mesh_messaging_) {
    return Error("Messaging not ready");
  }
  return mesh_messaging_->SendChargeRequired(peer_identity, floor_minor);
}

AccountSigningKeyLookup ConversationsHub::AccountSigningKeys() const {
  return [keys = account_keys_](const std::string& account_id) -> Roe<ByteVector> {
    if (!keys) {
      return Error("account signing keys unavailable");
    }
    auto record = keys->Signing().Resolve(ContactIdKindToString(core::ContactIdKind::Account), account_id);
    if (!record) {
      return record.error();
    }
    return RawSigningPublicKey(record->signing_public_key_b64, "the account signing key"); // held typed
  };
}

void ConversationsHub::WireRelayGrants() {
  if (!mesh_messaging_ || !contacts_ || !group_roster_) {
    return;
  }
  grant_peers_ = std::make_unique<RelayGrantPeers>(*contacts_, *group_roster_, [this]() {
    auto identity = identity_ ? identity_->Get() : Roe<LocalIdentity>(Error("no identity"));
    return identity ? identity->account_id : std::string();
  });
  RelayGrantCoordinator& grants = mesh_messaging_->RelayGrants();
  mesh_messaging_->SetRelayGrantStore(relay_grants_);
  grants.SetGrantedPeer([peers = grant_peers_.get()](const std::string& account) { return peers->Granted(account); });
  grants.SetBlockedPeer([peers = grant_peers_.get()](const std::string& account) { return peers->IsBlocked(account); });
  relays_.Clients().SetRelaySendHooks(grants.SendHooks());
  // Sends go into the recipient's relays, as its kept card lists them.
  // Its delivery (first / all) is followed for a contact's send only: we hold its grant.
  RelayRoutes routes = mesh_messaging_->RecipientRelayRoutes();
  routes.grant_held = [&grants](const std::string& recipient) { return grants.GrantFor(recipient).has_value(); };
  relays_.Clients().Sender().SetRoutes(std::move(routes));
  // The relays that accept a message's copies are noted on its row (a node relay's on the background, maybe later).
  relays_.Clients().Sender().SetOnCopyAccepted(mesh_messaging_->CopyAcceptedHook());
  system_controls_.Bind(grants.Family());
  // Each kind's sender rule (MessageKinds): our own devices' kinds from our account only; a contact's from a contact
  // not blocked; a peer's from an account we share a chat with (a contact, a group's member), not blocked.
  system_controls_.SetSenderRules(
      {.own_account = [identity = identity_]() -> std::string {
         auto account = identity->GetAccountId();
         return account ? *account : std::string();
       },
       .contact =
           [contacts = contacts_](const std::string& account) {
             auto contact = contacts->FindByIdentity(account, core::ContactIdKind::Account);
             return contact && *contact && (*contact)->trust != TrustLevel::Blocked;
           },
       .peer = [peers = grant_peers_.get()](
                   const std::string& account) { return peers->Granted(account) && !peers->IsBlocked(account); }});
  mesh_messaging_->SetTied(
      [peers = grant_peers_.get()](const std::string& account) { return peers->Granted(account); });
  // Invites to node relays (node_invite): the opening a line in the 1:1 chat with the other account, sent, held and
  // retried as any message; nothing more travels (the relay holds membership). A contact not blocked may be invited
  // to a relay we own. The invitee's chat with the owner also keeps Local lines of what paying for the relay came to.
  node_relay_chat_ = std::make_unique<NodeRelayChat>(
      *store_, *contacts_,
      NodeRelayChat::Ports{.send = [this](const std::string& thread_id, const std::string& text,
                                          const SendRelayOptions& options) -> Roe<ThreadMessage> {
                             return mesh_messaging_ ? mesh_messaging_->SendUserMessage(thread_id, text, options)
                                                    : Roe<ThreadMessage>(Error("messaging is down"));
                           },
                           .owner_of = [this](const RelayId& relay_id) -> std::optional<std::string> {
                             const OurNodeRelaysStore* const kept = relays_.NodeRelays().Store();
                             if (kept == nullptr) {
                               return std::nullopt;
                             }
                             const OurNodeRelaysList list = kept->List();
                             if (const ReceivedInvite* invite = list.InviteTo(relay_id)) {
                               return invite->invite.provider;
                             }
                             auto identity = identity_ ? identity_->Get() : Roe<LocalIdentity>(Error("no identity"));
                             const OurNodeRelay* relay = list.Find(relay_id);
                             if (relay != nullptr && identity && relay->owner != identity->account_id) {
                               return relay->owner;
                             }
                             return std::nullopt;
                           },
                           .changed =
                               [this](const std::string& /*thread_id*/) {
                                 if (inbox_) {
                                   inbox_->NotifyThreadChanged();
                                 }
                               },
                           .now_ms = {}});
  relays_.NodeRelays().SetAccountPorts(
      {.sign = [identity = identity_](const ByteVector& bytes) { return identity->SignBytes(bytes); },
       .own_key = [identity = identity_]() -> Roe<std::string> {
         auto loaded = identity->Get();
         if (!loaded) {
           return loaded.error();
         }
         return TypedKeyB64(pp::crypto::BlobKind::kSignaturePublicKey, loaded->account_signing_public_key_b64);
       },
       .account_key = [keys = account_keys_](const std::string& account) -> std::optional<std::string> {
         auto kept = keys ? keys->Kept(account) : Roe<std::optional<PeerCardRecord>>(Error("no keys"));
         if (!kept || !*kept || (*kept)->keys.signing_public_key_b64.empty()) {
           return std::nullopt;
         }
         return (*kept)->keys.signing_public_key_b64;
       },
       .open = [this](const std::string& account, const ThreadMessage& message) -> Roe<void> {
         return node_relay_chat_ ? node_relay_chat_->Open(account, message) : Roe<void>(Error("messaging is down"));
       },
       .mark =
           [this](const std::string& account, const RelayId& relay_id, const std::string& invitee,
                  const relay_invite::LineState state) {
             if (node_relay_chat_) {
               node_relay_chat_->Mark(account, relay_id, invitee, state);
             }
           },
       .invitable = [peers = grant_peers_.get()](
                        const std::string& account) { return peers->Granted(account) && !peers->IsBlocked(account); },
       .register_now =
           [this](const std::string& key) {
             if (const auto registrations = registrations_.OtherRelayRegistrations()) {
               registrations->MakeDue(key); // paid for: its backoff is over
             }
             registrations_.RegisterOnOtherRelaysSoon();
           }});
  if (RelayInvites* invites = relays_.NodeRelays().Invites()) {
    // An opening another device of ours sent: this device keeps the invite too, from the row (nothing synced).
    mesh_messaging_->SetOnSiblingCopy([invites](const ThreadMessage& row) {
      if (auto opening = relay_invite::Parse(row); opening && *opening) {
        invites->OnOwnOpening(**opening);
      }
    });
    system_controls_.Bind(relay_invite::MakeFamily(
        [invites](const relay_invite::Opening& opening, const std::string& sender, ThreadMessage& message) {
          return invites->OnOpening(opening, sender, message);
        }));
  }
  // A grantee's card names a new device (a linked or restored one): our grant goes to it too.
  if (peer_cards_) {
    peer_cards_->SetOnDevicesAdded([this](const std::string& account) {
      AppRuntime::PostWorkerNormal([this, account]() {
        if (mesh_messaging_ && IsMessagingReady() && !shutdown_requested_.load(std::memory_order_acquire)) {
          mesh_messaging_->RelayGrants().NoteNewDevices(account);
        }
      });
    });
    // A card dropped a device (an unlink): what that device held must stop working; the app's calls move their keys on.
    peer_cards_->SetOnDevicesRemoved([this](const std::string& account, const std::vector<std::string>& removed) {
      if (account == OwnAccountId() && mesh_messaging_) {
        if (auto self = mesh_messaging_->OwnAccountCards().DevicePeerId();
            self && std::find(removed.begin(), removed.end(), *self) != removed.end()) {
          return; // this device is the one taken off: nothing of ours to move on
        }
      }
      log().info << "devices unlinked account=" << pp::logging::LogId(account) << " count=" << removed.size();
      AppRuntime::PostWorkerNormal([this, account]() {
        if (on_account_devices_removed_ && !shutdown_requested_.load(std::memory_order_acquire)) {
          on_account_devices_removed_(account);
        }
      });
    });
  }
}

void ConversationsHub::SweepRelayGrantsSoon() {
  AppRuntime::PostWorkerNormal([this]() {
    if (!mesh_messaging_ || !grant_peers_ || !IsMessagingReady() ||
        shutdown_requested_.load(std::memory_order_acquire)) {
      return;
    }
    RelayGrantCoordinator& grants = mesh_messaging_->RelayGrants();
    for (const std::string& blocked : grant_peers_->Blocked()) {
      grants.Stop(blocked); // blocking stops renewal; the grant they hold runs out
    }
    grants.EnsureGranted(grant_peers_->All());
    if (RelayInvites* invites = relays_.NodeRelays().Invites()) {
      invites
          ->Check(); // invites to our relays: joined, revoked or run out (read there); ended for who is no longer a contact
    }
    registrations_.SweepReceipts(); // provider receipts: renewed with two days left, dropped when ended
  });
}

void ConversationsHub::BindCardAskFamily() {
  // Another account was told our list is newer than the one it keeps — it asks; we send the card.
  system_controls_.Bind(card_ask::MakeFamily([this](std::string to_device, std::string asker) {
    AppRuntime::PostWorkerNormal([this, to_device = std::move(to_device), asker = std::move(asker)]() {
      if (mesh_messaging_) {
        mesh_messaging_->AnswerCardAsk(to_device, asker);
      }
    });
  }));
}

void ConversationsHub::BindDeviceFeaturesFamily() {
  // Another device of ours tells what it can do: the device that issues our card writes it there (OwnAccount).
  system_controls_.Bind(
      device_features::MakeFamily([this](const device_features::Notice& notice, const SystemControlContext& context) {
        return own_account_.DeviceFeatures().OnNotice(notice, context);
      }));
}

void ConversationsHub::BindFileAskFamilies() {
  file_ask_answerer_ = std::make_shared<FileAskAnswerer>(FileAskAnswerPorts{
      .answers = [this](const std::string& to_device) { return own_account_.SpeaksFor(to_device); },
      .asked_reference = [this](const FileAsk& ask, const std::string& asker) -> std::optional<ContentRef> {
        return mesh_messaging_ ? mesh_messaging_->AskedFileReference(ask, asker) : std::nullopt;
      },
      .reseal = [this](const ContentRef& fields) { return ResealForFileAsk(fields); },
      .node_store = [this](const RelayId& relay_id) { return OurNodeStore(relay_id); },
      .https = [this](const std::filesystem::path& path, const uint64_t bytes) -> Roe<RelayFileUpload> {
        const std::shared_ptr<IBlobClient> blob = BlobClient();
        const std::string account = OwnAccountId();
        if (!blob || account.empty()) {
          return Error("No HTTPS relay to upload to");
        }
        return UploadRelayFile(*blob, account, path.string(), bytes, {});
      },
      .send_offer = [this](const std::string& asker, const FileOffer& offer) -> Roe<void> {
        auto notice = file_ask::BuildOffer(offer);
        if (!notice) {
          return notice.error();
        }
        if (!mesh_messaging_ || shutdown_requested_.load(std::memory_order_acquire)) {
          return Error("Messaging stopped");
        }
        return mesh_messaging_->Delivery().Lane().Send(asker, *notice);
      },
      .now_ms = []() { return util::NowUnixMs(); }});
  // An ask for a file of ours: answered on the node upload lane (it may upload), one at a time.
  system_controls_.Bind(file_ask::MakeAskFamily([this, answerer = file_ask_answerer_](FileAsk ask, std::string asker) {
    if (!AppRuntime::IsRunning()) {
      return;
    }
    transfer_lane_.Post(LargeTransferLane::Direction::NodeUpload,
                        [answerer, ask = std::move(ask), asker = std::move(asker)]() { answerer->Answer(ask, asker); });
  }));
  // An offer for a file we asked about (any device of ours may have asked): its place kept; the asking device
  // fetches again. The place is checked as any other: the bytes must be the referenced file's.
  system_controls_.Bind(file_ask::MakeOfferFamily([this](FileOffer offer, std::string /*answerer*/) {
    if (!attachment_downloads_) {
      return;
    }
    std::optional<AskedMessage> asked = Attachments().FileOffers().Take(offer, util::NowUnixMs());
    const bool placed = offer.result == FileOfferResult::Node || offer.result == FileOfferResult::Url;
    if (!asked || !placed || !AppRuntime::IsRunning()) {
      return;
    }
    AppRuntime::PostWorkerNormal([this, asked = std::move(*asked)]() {
      if (attachment_downloads_ && IsInitialized()) {
        Attachments().RetryDownload(asked.thread_id, asked.message_id, Store());
      }
    });
  }));
}

Roe<std::filesystem::path> ConversationsHub::ResealForFileAsk(const ContentRef& fields) {
  const std::shared_ptr<CasStore> content = Content();
  const ByteVector dek = Attachments().CopyDek();
  if (!content || dek.empty()) {
    return Error("The content store is locked");
  }
  auto plaintext = LoadAttachmentPlaintext(*content, fields.content_hash, dek);
  if (!plaintext) {
    return plaintext.error();
  }
  auto sealed = AttachmentContentCipher::EncryptWithNonce(fields.content_key, *plaintext, fields.blob_nonce);
  if (!sealed) {
    return sealed.error();
  }
  const std::filesystem::path dir = std::filesystem::path(data_dir_) / "blob_cipher" / "reshare";
  std::error_code made;
  std::filesystem::create_directories(dir, made);
  if (made) {
    return Error("Cannot write the sealed copy: " + made.message());
  }
  const std::filesystem::path path = dir / util::GenerateUuid();
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(sealed->ciphertext.data()),
            static_cast<std::streamsize>(sealed->ciphertext.size()));
  out.close();
  if (!out) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return Error("Cannot write the sealed copy");
  }
  return path;
}

Roe<void> ConversationsHub::AskForFile(const std::string& thread_id, const std::string& message_id) {
  if (!IsInitialized() || !mesh_messaging_ || !attachment_downloads_) {
    return Error("Messaging is not ready");
  }
  auto message = Store().GetMessage(thread_id, message_id);
  if (!message || !*message) {
    return Error("No such message");
  }
  const ThreadMessage& row = **message;
  FileOfferBook& offers = Attachments().FileOffers();
  const int64_t now_ms = util::NowUnixMs();
  const FileAskStanding standing = FileAskStandingOf(offers, row, FileAskSenders(), now_ms);
  if (standing.why_not) {
    return Error(static_cast<int32_t>(*standing.why_not), FileAskBlockedText(*standing.why_not));
  }
  const std::string& sender = row.sender_contact_id;
  const AskedFile& file = standing.file;
  auto self = mesh_messaging_->OwnAccountCards().DevicePeerId();
  if (!self) {
    return self.error();
  }
  // The device that sent it answers; a message without it is answered by the sender's main device.
  std::optional<std::string> to_device = row.sender_device;
  if (!to_device) {
    to_device = mesh_messaging_->MainDeviceOf(sender);
  }
  if (!to_device) {
    return Error("The sender's devices are not known");
  }
  auto thread = Store().GetThread(thread_id);
  FileAsk ask{.message_id = message_id,
              .group_id = thread && *thread && (*thread)->group_id ? *(*thread)->group_id : std::string(),
              .file = file,
              .to_device = *to_device,
              .from_device = *self,
              .can_https = true};
  for (const RelayId& relay_id : relays_.NodeRelays().StoreRelays()) {
    if (ask.can_nodes.size() < 8) {
      ask.can_nodes.push_back(relay_id.ToString());
    }
  }
  auto notice = file_ask::BuildAsk(ask);
  if (!notice) {
    return notice.error();
  }
  // With our card: the asking device may be one the sender does not know yet.
  if (auto sent = mesh_messaging_->Delivery().Lane().Send(sender, *notice, false, true); !sent) {
    return sent.error();
  }
  offers.NoteAsked(file, AskedMessage{.thread_id = thread_id, .message_id = message_id}, now_ms);
  return {};
}

std::optional<FileOffer> ConversationsHub::FileAskRefusal(const std::string& thread_id, const std::string& message_id) {
  if (!IsInitialized() || !attachment_downloads_) {
    return std::nullopt;
  }
  auto message = Store().GetMessage(thread_id, message_id);
  if (!message || !*message) {
    return std::nullopt;
  }
  return FileAskStandingOf(Attachments().FileOffers(), **message, FileAskSenders(), util::NowUnixMs()).refusal;
}

std::function<bool(const std::string&)> ConversationsHub::FileAskSenders() {
  return [this](const std::string& sender) {
    return mesh_messaging_ && mesh_messaging_->Delivery().Recipients().HasFeatures(sender, kDeviceFeatureFileAsk);
  };
}

void ConversationsHub::BindGroupLinkJoinFamily() {
  // A stranger asks to join by one of our links, or answers our ask — judged off the ingest.
  const auto post = [this](auto work) {
    AppRuntime::PostWorkerNormal([this, work = std::move(work)]() {
      if (group_links_) {
        work(*group_links_);
      }
    });
  };
  system_controls_.Bind(MakeGroupLinkJoinFamily(
      [identity = identity_]() -> std::optional<std::string> {
        auto account = identity->GetAccountId();
        if (!account || account->empty()) {
          return std::nullopt;
        }
        return *account;
      },
      GroupLinkJoinHandlers{
          .on_request =
              [post](GroupJoinRequest request, std::string joiner) {
                post([request = std::move(request), joiner = std::move(joiner)](GroupInviteLinkWorkflow& links) {
                  links.OnRequest(request, joiner);
                });
              },
          .on_preview =
              [post](GroupJoinPreview preview, std::string answerer) {
                post([preview = std::move(preview), answerer = std::move(answerer)](GroupInviteLinkWorkflow& links) {
                  links.OnPreview(preview, answerer);
                });
              },
          .on_refused =
              [post](GroupJoinRefused refused, std::string answerer) {
                post([refused = std::move(refused), answerer = std::move(answerer)](GroupInviteLinkWorkflow& links) {
                  links.OnRefused(refused, answerer);
                });
              },
          .on_confirm =
              [post](GroupJoinConfirm confirm, std::string joiner) {
                post([confirm = std::move(confirm), joiner = std::move(joiner)](GroupInviteLinkWorkflow& links) {
                  links.OnConfirm(confirm, joiner);
                });
              },
      }));
}

void ConversationsHub::BindCopyAskFamily() {
  // Another account's device asks for a copy of what we sent it never got — answered off the ingest.
  system_controls_.Bind(copy_ask::MakeFamily([this](CopyAsk ask, std::string asker) {
    AppRuntime::PostWorkerNormal([this, ask = std::move(ask), asker = std::move(asker)]() {
      if (mesh_messaging_) {
        mesh_messaging_->AnswerCopyAsk(ask, asker);
      }
    });
  }));
}

void ConversationsHub::BindGroupRosterSyncFamily() {
  system_controls_.Bind(MakeGroupRosterSyncFamily(
      *group_roster_,
      [identity = identity_]() -> std::optional<std::string> {
        auto account = identity->GetAccountId();
        if (!account || account->empty()) {
          return std::nullopt;
        }
        return *account;
      },
      [this](group_roster_sync_codec::RosterRequest request, std::string asker) {
        // Off the ingest: the owner signs its answer.
        AppRuntime::PostWorkerNormal([this, request = std::move(request), asker = std::move(asker)]() {
          if (group_membership_) {
            if (auto answered = group_membership_->AnswerRosterRequest(request, asker); !answered) {
              log().warning << "Roster answer to " << pp::logging::LogId(asker)
                            << " failed: " << answered.error().message;
            }
          }
        });
      },
      [this](GroupDissolvedEnd end) {
        // A group ended by an answer to our check, or by our own other device: its line and notice, off the ingest.
        AppRuntime::PostWorkerNormal([this, end = std::move(end)]() {
          if (group_membership_) {
            group_membership_->OnGroupDissolvedElsewhere(end);
          }
        });
      },
      GroupRosterSyncHooks{
          .cards = [this](const std::string& account) -> std::optional<AccountCard> {
            return mesh_messaging_ ? mesh_messaging_->GroupChangeCards()(account) : std::nullopt;
          },
          // The changes a reply brought, their lines (and the owner's fold), off the ingest.
          .on_applied =
              [this](std::string group_id, std::vector<GroupChange> applied) {
                AppRuntime::PostWorkerNormal([this, group_id = std::move(group_id), applied = std::move(applied)]() {
                  if (group_membership_) {
                    group_membership_->OnChangesApplied(group_id, applied);
                  }
                });
              },
          .on_picture =
              [this](std::string group_id, GroupChange change) {
                AppRuntime::PostWorkerNormal([this, group_id = std::move(group_id), change = std::move(change)]() {
                  if (group_membership_) {
                    group_membership_->OnPictureApplied(group_id, change);
                  }
                });
              },
          .on_lost =
              [this](std::string group_id, std::vector<GroupChange> lost) {
                AppRuntime::PostWorkerNormal([this, group_id = std::move(group_id), lost = std::move(lost)]() {
                  if (group_membership_) {
                    group_membership_->OnChangesLost(group_id, lost);
                  }
                });
              },
          .ask_more =
              [this](std::string group_id, std::string replier, std::string after) {
                AppRuntime::PostWorkerNormal(
                    [this, group_id = std::move(group_id), replier = std::move(replier), after = std::move(after)]() {
                      if (group_membership_) {
                        (void)group_membership_->StartCatchUp(group_id, replier, after);
                      }
                    });
              },
      }));
}

void ConversationsHub::BindPricingFamilies() {
  system_controls_.Bind(MakeInitiationBillingFamily(*initiation_billing_, [identity = identity_]() -> int64_t {
    auto local = identity->Get();
    return local ? local->initiation_floor : 0;
  }));
  system_controls_.Bind(MakePaymentPromiseFamily(
      *payment_promises_,
      [identity = identity_]() -> std::optional<std::string> {
        auto account = identity->GetAccountId();
        if (!account || account->empty()) {
          return std::nullopt;
        }
        return *account;
      },
      AccountSigningKeys()));
}

Roe<PaymentPromise> ConversationsHub::CreatePaymentPromiseOffer(const PaymentPromiseLifecycle::OfferParams& params) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return PaymentPromiseLifecycle::CreateOffer(*payment_promises_, Identity(), params);
}

Roe<PaymentPromise> ConversationsHub::CreatePaymentPromiseOfferForThread(const std::string& thread_id,
                                                                         PaymentPromiseLifecycle::OfferParams params) {
  if (thread_id.empty()) {
    return Error("thread_id required");
  }
  params.service_ref = "thread:" + thread_id;
  params.release_rule = PaymentPromiseReleaseRule::PayerAck;
  return CreatePaymentPromiseOffer(params);
}

Roe<PaymentPromise> ConversationsHub::AcceptPaymentPromise(const std::string& promise_id) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return PaymentPromiseLifecycle::Accept(*payment_promises_, Identity(), promise_id);
}

Roe<PaymentPromise> ConversationsHub::MarkPaymentPromiseDelivering(const std::string& promise_id) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return PaymentPromiseLifecycle::MarkDelivering(*payment_promises_, promise_id);
}

Roe<PaymentPromise> ConversationsHub::RecordPaymentPromiseOutcome(const std::string& promise_id,
                                                                  const PaymentPromiseState outcome,
                                                                  const std::string& note) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return PaymentPromiseLifecycle::RecordOutcome(*payment_promises_, Identity(), promise_id, outcome, note);
}

Roe<void> ConversationsHub::AvoidPaymentPromiseCounterparty(const std::string& promise_id) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return PaymentPromiseLifecycle::AvoidCounterparty(*payment_promises_, Contacts(), Identity(), promise_id);
}

Roe<std::vector<PaymentPromise>> ConversationsHub::ListPaymentPromises() const {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return payment_promises_->List();
}

Roe<std::optional<PaymentPromise>> ConversationsHub::GetPaymentPromise(const std::string& promise_id) const {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return payment_promises_->Get(promise_id);
}

Roe<std::vector<PaymentPromise>> ConversationsHub::ListPendingInboundPaymentPromises() const {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return payment_promises_->ListPendingInbound();
}

Roe<std::optional<PaymentPromise>> ConversationsHub::GetPendingInboundPaymentPromise(
    const std::string& promise_id) const {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return payment_promises_->GetPendingInbound(promise_id);
}

Roe<PaymentPromise> ConversationsHub::AcceptInboundPaymentPromise(const std::string& promise_id) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return PaymentPromiseLifecycle::CommitInbound(*payment_promises_, Identity(), AccountSigningKeys(), promise_id);
}

Roe<bool> ConversationsHub::IgnoreInboundPaymentPromise(const std::string& promise_id) {
  if (!payment_promises_) {
    return Error("payment promise store unavailable");
  }
  return payment_promises_->IgnoreInbound(promise_id);
}

bool ConversationsHub::ShouldAvoidPaymentCounterparty(const std::string& other_account_id) {
  if (!payment_promises_ || other_account_id.empty()) {
    return false;
  }
  auto local = Identity().GetAccountId();
  if (!local) {
    return false;
  }
  return PaymentPromiseAvoid::ShouldAvoid(*payment_promises_, Contacts(), *local, other_account_id);
}

Roe<ThreadMessage> ConversationsHub::BuildPaymentPromiseControlMessage(const std::string& thread_id,
                                                                       const PaymentPromiseControlType type,
                                                                       const PaymentPromise& promise,
                                                                       const std::string& body_text) {
  return PaymentPromiseWireCodec::BuildSystemMessage(thread_id, type, promise, body_text);
}

void ConversationsHub::Apply(const NetworkConfig& next) {
  if (!initialized_) {
    return;
  }

  const bool service_urls_changed = next.relay.base_url != config_.relay.base_url ||
                                    next.directory.base_url != config_.directory.base_url ||
                                    next.directory.transport != config_.directory.transport ||
                                    next.directory.providers != config_.directory.providers ||
                                    next.registration.base_url != config_.registration.base_url;
  const bool mesh_changed =
      next.node_enabled != config_.mesh.node_enabled || next.circuit_relay != config_.mesh.capabilities.circuit_relay ||
      next.media_relay != config_.mesh.capabilities.media_relay || next.dht != config_.mesh.capabilities.dht ||
      next.prefer_contacts_for_routing != config_.mesh.prefer_contacts_for_routing ||
      next.trusted_relays_only != config_.mesh.trusted_relays_only; // relay deps are built at Wire

  config_.relay = next.relay;
  config_.directory = next.directory;
  config_.registration = next.registration;
  config_.mesh.node_enabled = next.node_enabled;
  config_.mesh.capabilities.circuit_relay = next.circuit_relay;
  config_.mesh.capabilities.media_relay = next.media_relay;
  config_.mesh.capabilities.dht = next.dht;
  config_.mesh.prefer_contacts_for_routing = next.prefer_contacts_for_routing;
  config_.mesh.direct_connections = next.direct_connections;
  config_.mesh.trusted_relays_only = next.trusted_relays_only;
  config_.mesh.reachable_without_relay = next.reachable_without_relay;
  // The session publishes the slice again (who may learn our address too) and keeps us reachable or not.
  HubLifecycleListener* const listener = Listener();
  if (listener) {
    listener->OnMeshSettingsChanged();
  }

  if (service_urls_changed) {
    UpdateOrgBackendClients(config_); // our relays to messaging too (WireOurRelays)
    if (actions_) {
      actions_->SetRegistrationClient(Registration());
    }
  }
  if (mesh_changed && messaging_ready_ && NetworkRuns()) {
    // What the role hosts or serves changed while the mesh runs: take the whole slice; the session rewires around it.
    config_.mesh = next.mesh;
    if (listener) {
      listener->RefreshMeshCapabilities();
    }
  }
}

void ConversationsHub::Apply(const PolicyPrefs& prefs) {
  policy_ = prefs; // a stack built later takes it too
  if (!initialized_) {
    return;
  }
  if (group_invite_gate_) {
    group_invite_gate_->SetInboundPolicy(prefs.group_invite_policy);
  }
  if (group_membership_) {
    group_membership_->SetInboundPolicy(prefs.group_invite_policy);
  }
  if (attachment_downloads_) {
    attachment_downloads_->SetDownloadPolicy(EffectiveAttachmentDownloadPolicy(
        prefs.attachment_download_policy, prefs.attachment_auto_on_wifi, prefs.attachment_auto_on_cellular));
    FeedAttachmentNetwork();
  }
  NotifyPolicyPrefs(prefs);
}

void ConversationsHub::Apply(const NotificationPrefs& prefs) {
  AppLifecycle::SetStayConnected(prefs.stay_connected);
  if (!initialized_ || !messaging_ready_) {
    return;
  }
  // Banners only: the push registration does not follow the setting.
  (void)PushDeviceCoordinator::Register(relays_);
}

void ConversationsHub::SuspendMeshColdPeers() {
  if (HubLifecycleListener* listener = Listener()) {
    listener->SuspendMeshColdPeers(); // the session re-evaluates the mobile ephemeral listen
  }
}

void ConversationsHub::OnAppBackground() {
  if (messaging_ready_) {
    SuspendMeshColdPeers();
  }
}

void ConversationsHub::OnAppForeground() {
  // The mesh's side first (the session's: its UDP socket checked).
  if (HubLifecycleListener* listener = Listener()) {
    listener->OnAppForeground();
  }
  // The open chat's peer is the one the user is about to talk to: warm its link.
  if (!messaging_ready_ || !mesh_messaging_ || !inbox_) {
    return;
  }
  relays_.RecheckRelayIdentitiesSoon(); // a relay not checked yet is asked now (it may have failed while suspended)
  own_account_.RetryOwnCardRecoverySoon();
  if (const std::string active = inbox_->ActiveThreadId(); !active.empty()) {
    mesh_messaging_->NoteChatOpened(active);
  }
}

void ConversationsHub::FlushForExit() {
  if (!initialized_) {
    return;
  }
  store_->Flush();
  contacts_->Flush();
  if (messaging_ready_) {
    identity_->Flush();
  }
}

void ConversationsHub::UnhookMessaging() {
  if (mesh_messaging_) {
    mesh_messaging_->SetOnRelayPollChanged(nullptr);
    mesh_messaging_->SetOnRelayNotRegistered(nullptr);
    InvalidateRelayRegistrationSignals();
    mesh_messaging_->SetOnMessagesChanged(nullptr);
    mesh_messaging_->SetOnDeliveryNotice(nullptr);
    mesh_messaging_->SetOnBackgroundUnread(nullptr);
    mesh_messaging_->SetGroupMembership(nullptr);
    mesh_messaging_->SetOnSiblingNotice(nullptr);
    mesh_messaging_->OwnAccountCards().SetOnDeviceJoined(nullptr);
    mesh_messaging_->OwnAccountCards().SetOwnCardLookup(nullptr);
    mesh_messaging_->OwnAccountCards().SetOnRecoveryChanged(nullptr);
    mesh_messaging_->SetOnInboxPolled(nullptr);
    mesh_messaging_->SetOnOwnCardChanged(nullptr);
  }
  if (inbox_) {
    inbox_->SetGroupMembership(nullptr);
    inbox_->SetCancelPendingSend(nullptr);
    inbox_->SetFileAskSenders(nullptr);
  }
}

void ConversationsHub::UnregisterDekConsumers() {
  if (secrets_ != nullptr) {
    if (attachment_downloads_) {
      secrets_->UnregisterDekConsumer(attachment_downloads_.get());
    }
    if (mesh_messaging_) {
      if (const auto peer_blob = mesh_messaging_->PeerBlobService()) {
        secrets_->UnregisterDekConsumer(peer_blob.get());
      }
    }
    if (identity_) {
      secrets_->UnregisterDekConsumer(identity_);
    }
    for (IDekConsumer* at_rest : at_rest_) {
      secrets_->UnregisterDekConsumer(at_rest);
    }
    if (HubLifecycleListener* listener = Listener()) {
      listener->UnregisterDekConsumers(*secrets_);
    }
  }
}

void ConversationsHub::Shutdown() {
  if (!initialized_) {
    return;
  }

  shutdown_requested_.store(true, std::memory_order_release);
  if (const std::shared_ptr<GroupAssets> pictures = GroupPictures()) {
    pictures->Close(); // its transfers end; it asks the groups, the relays and messaging
  }
  CloseGroups(); // a worker's step with the groups ends before anything it reaches goes
  // My relays first: a change in progress ends (its ports stop here) before anything it touches goes; then the
  // other relays' registrations (a queued run, a revoke), before the identity they sign with.
  relays_.CloseWorkflows();
  registrations_.Close();
  // The unknown-network timer (and its UI post) of this run never reach the hub again; a later run arms its own.
  attachment_network_lifetime_.InvalidateAndWait();
  attachment_network_timer_armed_.store(false);
  link_status_.Stop();                             // the status line's Unknown timer of this run
  storage_callbacks_lifetime_.InvalidateAndWait(); // the attachment change reports of this run (rewired at Initialize)
  if (attachment_downloads_) {
    // The workflow outlives the run (rewired at the next Initialize) and is let go by the secrets before their ClearDek:
    // its wake stops here and the downloads queued by themselves go (a tapped or running one goes on as before).
    attachment_downloads_->CancelAutomaticDownloads();
  }
  transfer_lane_.Shutdown(); // aborts a transfer at its next progress tick and joins both lane threads
  AppLifecycle::RemoveListener(lifecycle_background_id_);
  AppLifecycle::RemoveListener(lifecycle_foreground_id_);
  lifecycle_background_id_ = 0;
  lifecycle_foreground_id_ = 0;

  on_messaging_ready_ = nullptr;
  agent_inbound_ = {};

  if (router_) {
    router_->SetOnLocalAction(nullptr);
    router_->SetSharedAiConfirmCallback(nullptr);
  }
  if (actions_) {
    actions_->SetOnActionMessage(nullptr);
  }
  if (inbox_) {
    inbox_->SetOnThreadChanged(nullptr);
  }
  UnhookMessaging();
  // The listener is read once for the whole way down (it is set before Initialize and cleared after Shutdown).
  HubLifecycleListener* const listener = Listener();
  if (listener) {
    listener->OnTeardownStarting();
  }

  router_.reset();
  store_->Flush();
  contacts_->Flush();
  StopCoordinatorTimers();
  on_participant_wake_ = nullptr;
  on_account_devices_removed_ = nullptr;
  on_messaging_ready_ = nullptr;
  if (messaging_ready_) {
    identity_->Flush();
  }
  actions_.reset();
  // Unregister DEK consumers before StopMesh → DetachAmpTransports stops peer_blob: the profile key's engine keeps no
  // entry for a transport that went.
  UnregisterDekConsumers();
  // The session stops the mesh (joins MeshPump) before dropping session façade; messaging's transports detach on its
  // way down (DetachFromMesh).
  if (listener) {
    listener->StopMesh();
  }
  // What rides the hub lets go of messaging before it goes (it may deliver through it).
  if (listener) {
    listener->OnMessagingDropped();
  }
  // The relay client and the lane let go of the grants before they go with the orchestrator (and the sender, of the
  // cards it reads relays from).
  relays_.Clients().SetRelaySendHooks({});
  relays_.Clients().Sender().SetRoutes({});
  relays_.Clients().Sender().SetOnCopyAccepted(nullptr);
  system_controls_.Unbind(relay_grant::kFamily);
  system_controls_.Unbind(relay_invite::kFamily);
  system_controls_.Unbind(device_features::kFamily);
  system_controls_.Unbind(kFileAskFamily);
  system_controls_.Unbind(kFileOfferFamily);
  if (peer_cards_) {
    peer_cards_->SetOnDevicesAdded(nullptr);
    peer_cards_->SetOnDevicesRemoved(nullptr);
  }
  if (watched_cards_) {
    watched_cards_->Watch(nullptr, nullptr); // it calls into the messaging that goes below
  }
  // Destroy P2P before groups — P2P held a non-owning Groups pointer.
  UnbindLinkStatus();
  mesh_messaging_.reset();
  // Nothing receives any more: the pricing families may let go of their stores.
  system_controls_.Unbind(kInitiationBillingFamily);
  system_controls_.Unbind(kPaymentPromiseFamily);
  system_controls_.Unbind(kGroupRosterSyncFamily);
  system_controls_.Unbind(kCopyAskFamily);
  system_controls_.Unbind(kCardAskFamily);
  system_controls_.Unbind(kGroupLinkJoinFamily);
  own_account_.CloseLocker(); // before the identity it seals with goes
  DropGroupAssets();
  group_links_.reset();
  group_membership_.reset();
  group_messaging_.reset();
  grant_peers_.reset();
  node_relay_chat_.reset();
  // The profile's stores and data objects are the session's (ProfileData): the hub lets go of each where it freed it
  // when it owned them, and the session closes them, in this order, after this Shutdown.
  relay_grants_ = nullptr;
  group_invite_gate_.reset();
  if (group_roster_) {
    group_roster_->SetOnChanged(nullptr); // the rosters outlive the hub's Shutdown now
  }
  group_roster_ = nullptr;
  invite_links_ = nullptr;
  group_missed_ = nullptr;
  group_asset_store_ = nullptr;
  thread_prefs_ = nullptr;
  if (inbox_) {
    inbox_->SetThreadMentions(nullptr);
  }
  thread_mentions_ = nullptr;
  known_people_.Close(); // the contact page's Refresh, the contact cards, the profiles' refresh
  own_account_.Close();  // our own photo's sync
  UnwireCardReaders();
  if (account_keys_) {
    account_keys_->SetOwnAccount(nullptr); // the resolver outlives the hub's Shutdown now (the session closes it)
  }
  account_keys_ = nullptr;
  if (peer_cards_) {
    peer_cards_->SetOnNewerCard(nullptr); // the kept cards outlive the hub's Shutdown now
  }
  peer_cards_ = nullptr;
  watched_cards_ = nullptr;
  if (attachment_downloads_) {
    attachment_downloads_->SetContent(nullptr); // a worker still running keeps its own reference
  }
  content_.reset(); // the hub's share; the session holds the store until it closes the profile
  // What rides the hub frees the rest (its media, key and session stores) after the DEK unregister above.
  // ... and the session's mesh drops its objects and its directory cache.
  if (listener) {
    listener->OnShutdown();
  }
  psk_store_ = nullptr;
  control_lane_seen_ = nullptr;
  inbox_.reset();
  peer_labels_.reset();
  if (directory_shadows_) {
    // The nicknames outlive the hub's Shutdown now (the session closes them): the hub takes its hooks off them.
    directory_shadows_->SetOnUpdated(nullptr);
    directory_shadows_->SetOnHitCached(nullptr);
  }
  directory_shadows_ = nullptr;
  relays_.CloseClients();      // the pins' hooks too (a client in flight may hold them longer)
  SetSigningIdentity(nullptr); // before the identity goes: no signing reaches it after this
  identity_ = nullptr;
  if (contacts_) {
    contacts_->SetOnChanged({});
  }
  contacts_ = nullptr;
  store_ = nullptr;
  at_rest_.clear();
  // The pricing stores go with the rest of the profile: nothing reads a closed profile's (a reset wipes its folder).
  payment_promises_ = nullptr;
  initiation_billing_ = nullptr;
  // The key stores forget the profile's keys when the session closes its runtimes' profile part, right after this.
  if (own_runtimes_) {
    own_runtimes_->CloseProfile(); // a hub built alone stands in for the session
  }
  messaging_ready_ = false;
  mesh_ready_ = false;
  initialized_ = false;
}

InboxController& ConversationsHub::Inbox() {
  return *inbox_;
}

IThreadLocalPrefsStore& ConversationsHub::ThreadPrefs() {
  return *thread_prefs_;
}

IThreadMentionsStore* ConversationsHub::ThreadMentions() {
  return thread_mentions_;
}

MeshDeliveryOrchestrator& ConversationsHub::MeshMessaging() {
  return *mesh_messaging_;
}

GroupMembershipWorkflow& ConversationsHub::Groups() {
  return *group_membership_;
}

bool ConversationsHub::WithGroups(const std::function<void(GroupMembershipWorkflow&)>& step) {
  bool ran = false;
  // Counted while it runs (CloseGroups waits for it); the open flag is read inside, so a step that saw it open is
  // waited for and one that comes after sees it closed.
  groups_lifetime_.Bind([this, &step, &ran]() {
    if (!groups_open_.load() || !group_membership_) {
      return;
    }
    step(*group_membership_);
    ran = true;
  })();
  return ran;
}

void ConversationsHub::CloseGroups() {
  groups_open_.store(false);
  groups_lifetime_.InvalidateAndWait();
}

MessageRouter& ConversationsHub::Router() {
  return *router_;
}

ContactActionDispatcher& ConversationsHub::Actions() {
  return *actions_;
}

IThreadStore& ConversationsHub::Store() {
  return *store_;
}

ContactsStore& ConversationsHub::Contacts() {
  return *contacts_;
}

IdentityStore& ConversationsHub::Identity() {
  return *identity_;
}

IPeerSessionStore* ConversationsHub::PeerSessions() {
  return psk_store_;
}

ProfileSecretsEngine* ConversationsHub::Secrets() {
  return secrets_;
}

ContactCardExchange& ConversationsHub::ContactCards() {
  return *known_people_.Cards();
}

Roe<OwnDeviceList> ConversationsHub::OwnDevices() {
  return own_account_.OwnDevices();
}

std::vector<DeviceNameEntry> ConversationsHub::OwnDeviceNames() {
  return own_account_.OwnDeviceNames();
}

Roe<void> ConversationsHub::RenameOwnDevice(const std::string& peer_id, const std::string& name) {
  return own_account_.RenameOwnDevice(peer_id, name);
}

Roe<void> ConversationsHub::RemoveOwnDevice(const std::string& peer_id) {
  return own_account_.RemoveOwnDevice(peer_id);
}

Roe<void> ConversationsHub::StartNewDeviceList() {
  return own_account_.StartNewDeviceList();
}

void ConversationsHub::SetOnOwnDevicesChanged(std::function<void()> callback) {
  own_account_.SetOnOwnDevicesChanged(std::move(callback));
}

void ConversationsHub::SetDeviceRemovedWatch(std::function<void()> callback) {
  own_account_.SetDeviceRemovedWatch(std::move(callback));
}

std::unordered_set<std::string> AutoDownloadSenders(const std::vector<Contact>& contacts) {
  std::unordered_set<std::string> senders;
  for (const Contact& contact : contacts) {
    if (contact.trust == TrustLevel::Blocked) {
      continue;
    }
    senders.insert(contact.id);
    if (auto account = ContactAccountId(contact)) {
      senders.insert(*account); // what a received message names its sender by
    }
  }
  return senders;
}

std::vector<std::string> SendersNoLongerAutoDownloaded(const std::unordered_set<std::string>& before,
                                                       const std::unordered_set<std::string>& after) {
  std::vector<std::string> gone;
  for (const std::string& sender : before) {
    if (!after.contains(sender)) {
      gone.push_back(sender);
    }
  }
  return gone;
}

void AutoDownloadSenderWatch::Reset(const ContactsStore& contacts) {
  senders_.reset(); // never another run's (or account's) senders
  if (auto listed = contacts.List()) {
    senders_ = AutoDownloadSenders(*listed);
  }
}

void AutoDownloadSenderWatch::OnContactsChanged(const ContactsStore& contacts, AttachmentFetchWorkflow* downloads) {
  auto listed = contacts.List();
  if (!listed) {
    return;
  }
  std::unordered_set<std::string> now = AutoDownloadSenders(*listed);
  if (senders_ && downloads) {
    for (const std::string& sender : SendersNoLongerAutoDownloaded(*senders_, now)) {
      downloads->CancelQueuedFromSender(sender);
    }
  }
  senders_ = std::move(now);
}

void ConversationsHub::DropDownloadsOfGoneContacts() {
  if (contacts_) {
    auto_download_senders_.OnContactsChanged(*contacts_, attachment_downloads_.get());
  }
}

void ConversationsHub::SetOnContactsChanged(std::function<void()> callback) {
  std::lock_guard lock(contacts_changed_mu_);
  on_contacts_changed_ = std::move(callback);
}

void ConversationsHub::SetOnAccountSyncResult(std::function<void(AccountSyncResult)> callback) {
  own_account_.SetOnAccountSyncResult(std::move(callback));
}

Roe<void> ConversationsHub::MakeMainDevice(const std::string& peer_id) {
  return own_account_.MakeMainDevice(peer_id);
}

bool ConversationsHub::OnlyDeviceOnAccount() {
  return own_account_.OnlyDeviceOnAccount();
}

bool ConversationsHub::RunOnHubThread(std::function<void()> task) {
  if (!AppRuntime::IsRunning() || AppRuntime::CurrentlyOnUI()) {
    task();
    return true;
  }
  enum : int { kWaiting, kTaken, kGivenUp };
  auto state = std::make_shared<std::atomic<int>>(kWaiting);
  auto done = std::make_shared<std::promise<void>>();
  std::future<void> finished = done->get_future();
  AppRuntime::PostUI([task = std::move(task), state, done]() {
    int waiting = kWaiting;
    if (state->compare_exchange_strong(waiting, kTaken)) {
      task();
    }
    done->set_value();
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (finished.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
    if (!shutdown_requested_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
      continue;
    }
    int waiting = kWaiting;
    if (state->compare_exchange_strong(waiting, kGivenUp)) {
      log().warning << "the hub's thread did not take the task (10 s, or the hub stops); it does not run";
      return false;
    }
    finished.wait(); // taken already: it ends on the hub's thread
    return true;
  }
  return true;
}

std::shared_ptr<RelayRegistrationsWorkflow> ConversationsHub::OtherRelayRegistrations() const {
  return registrations_.OtherRelayRegistrations();
}

MyRelaysWorkflow::Ports ConversationsHub::MyRelaysPorts() {
  // The account's side of a change; the relays' (the probe, leave, the identity ports, changed) are RelayAccess' own.
  MyRelaysWorkflow::Ports ports;
  ports.main_device = [this]() { return own_account_.IsMainDevice(); };
  ports.apply = [this]() {
    auto applied = std::make_shared<bool>(false);
    const bool ran = RunOnHubThread([this, applied]() {
      if (!initialized_ || shutdown_requested_.load(std::memory_order_acquire)) {
        return;
      }
      UpdateOrgBackendClients(config_); // clients, inboxes and the card's relays follow the list
      if (actions_) {
        actions_->SetRegistrationClient(Registration());
      }
      *applied = true;
    });
    return ran && *applied;
  };
  ports.register_preferred = [this]() -> Roe<void> {
    if (shutdown_requested_.load(std::memory_order_acquire)) {
      return Error(MyRelaysWorkflow::kClosed);
    }
    return registrations_.RenewAtPreferred(); // the card lists the new order: renewed there, push with it
  };
  ports.preferred_registration = [this]() -> std::optional<RelayRegistrationRecord> {
    if (shutdown_requested_.load(std::memory_order_acquire)) {
      return std::nullopt;
    }
    return registrations_.PreferredRegistrationRecord();
  };
  ports.announce = [this]() { own_account_.ReissueAndAnnounceCard(); };
  return ports;
}

Roe<OurRelaysStatus> ConversationsHub::OurRelays() {
  return relays_.Status();
}

Roe<void> ConversationsHub::AddNodeRelay(const std::string& text) {
  NodeRelaysWorkflow* const workflow = relays_.NodeRelays().Workflow();
  return workflow ? workflow->Add(text) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> ConversationsHub::RemoveNodeRelay(const RelayId& relay_id) {
  NodeRelaysWorkflow* const workflow = relays_.NodeRelays().Workflow();
  return workflow ? workflow->Remove(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<std::string> ConversationsHub::NodeRelayLinkText(const RelayId& relay_id) {
  NodeRelaysWorkflow* const workflow = relays_.NodeRelays().Workflow();
  return workflow ? workflow->LinkText(relay_id) : Roe<std::string>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> ConversationsHub::InviteToMyRelay(const std::string& account_id, const RelayId& relay_id) {
  RelayInvites* const invites = relays_.NodeRelays().Invites();
  return invites ? invites->Invite(account_id, relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> ConversationsHub::RevokeRelayInvites(const std::string& account_id, const bool delete_mail) {
  RelayInvites* const invites = relays_.NodeRelays().Invites();
  return invites ? invites->Revoke(account_id, delete_mail) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

std::vector<IssuedInvite> ConversationsHub::RelayInvitesIssued(const RelayId& relay_id) {
  RelayInvites* const invites = relays_.NodeRelays().Invites();
  if (!invites) {
    return {};
  }
  ReadRelayInvitesSoon(relay_id, std::nullopt); // the person looks: who joined since, read at the relay
  return invites->IssuedTo(relay_id);
}

void ConversationsHub::ReadRelayInvitesSoon(const std::optional<RelayId>& relay_id,
                                            const std::optional<std::string>& invitee) {
  AppRuntime::PostWorkerNormal([this, relay_id, invitee]() {
    if (!IsMessagingReady() || shutdown_requested_.load(std::memory_order_acquire)) {
      return;
    }
    if (RelayInvites* invites = relays_.NodeRelays().Invites()) {
      invites->Read(relay_id, invitee); // each relay at most once per RelayInvites::kReadAgainMs
    }
  });
}

std::vector<ReceivedInvite> ConversationsHub::PendingRelayInvites() {
  RelayInvites* const invites = relays_.NodeRelays().Invites();
  return invites ? invites->Pending() : std::vector<ReceivedInvite>{};
}

Roe<void> ConversationsHub::AcceptRelayInvite(const RelayId& relay_id) {
  RelayInvites* const invites = relays_.NodeRelays().Invites();
  return invites ? invites->Join(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> ConversationsHub::DeclineRelayInvite(const RelayId& relay_id) {
  RelayInvites* const invites = relays_.NodeRelays().Invites();
  return invites ? invites->NotNow(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<RelayOffersAnswer> ConversationsHub::NodeRelayOffersAnswer(const RelayId& relay_id) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  auto answer =
      payments ? payments->OffersAnswer(relay_id) : Roe<RelayOffersAnswer>(Error(NodeRelaysWorkflow::kClosed));
  if (answer && node_relay_chat_) {
    node_relay_chat_->NoteOffers(relay_id, *answer); // the owner's node stops: a line, once
  }
  return answer;
}

void ConversationsHub::NotePayment(const RelayId& relay_id, const Roe<NodeRelayPayment>& payment) {
  if (payment && !payment->revoked && payment->outcome == RelayPayQuoteOutcome::kAnswered && node_relay_chat_) {
    node_relay_chat_->NotePayment(relay_id, payment->quote, !payment->request_text.empty());
  }
}

Roe<RelayEndSetOutcome> ConversationsHub::SetNodeRelayEnd(const RelayId& relay_id, const int64_t ends_at_ms) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  return payments ? payments->SetEnd(relay_id, ends_at_ms)
                  : Roe<RelayEndSetOutcome>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<RelayOfferSetResult> ConversationsHub::SetNodeRelayOfferResult(const RelayId& relay_id, const RelayOffer& terms,
                                                                   const std::optional<RelayPayTo>& pay_to) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  return payments ? payments->SetOfferResult(relay_id, terms, pay_to)
                  : Roe<RelayOfferSetResult>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<std::vector<RelayOffer>> ConversationsHub::NodeRelayOffers(const RelayId& relay_id) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  return payments ? payments->Offers(relay_id) : Roe<std::vector<RelayOffer>>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<RelayOfferSetOutcome> ConversationsHub::SetNodeRelayOffer(const RelayId& relay_id, const RelayOffer& terms,
                                                              const std::optional<RelayPayTo>& pay_to) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  return payments ? payments->SetOffer(relay_id, terms, pay_to)
                  : Roe<RelayOfferSetOutcome>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<NodeRelayPayment> ConversationsHub::NodeRelayPayQuote(const RelayId& relay_id, const uint64_t periods) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  auto quote =
      payments ? payments->Quote(relay_id, periods) : Roe<NodeRelayPayment>(Error(NodeRelaysWorkflow::kClosed));
  NotePayment(relay_id, quote);
  return quote;
}

Roe<NodeRelayPayment> ConversationsHub::NodeRelayPayStatus(const RelayId& relay_id) {
  NodeRelayPayments* const payments = relays_.NodeRelays().Payments();
  auto status = payments ? payments->Status(relay_id) : Roe<NodeRelayPayment>(Error(NodeRelaysWorkflow::kClosed));
  NotePayment(relay_id, status);
  return status;
}

Roe<RelayOwnerStatus> ConversationsHub::NodeRelayOwnerStatus(const RelayId& relay_id) {
  return relays_.NodeRelays().OwnerStatus(relay_id);
}

Roe<NodeRelayMembers> ConversationsHub::NodeRelayOwnerMembers(const RelayId& relay_id) {
  return relays_.NodeRelays().OwnerMembers(relay_id);
}

Roe<void> ConversationsHub::SetDelivery(const DeliveryMode mode) {
  NodeRelaysWorkflow* const workflow = relays_.NodeRelays().Workflow();
  return workflow ? workflow->SetDelivery(mode) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

DeliveryMode ConversationsHub::Delivery() {
  return relays_.NodeRelays().Delivery();
}

std::shared_ptr<IRelayTransport> ConversationsHub::NodeClaimTransport(const NodeClaimCode& code) {
  return relays_.NodeRelays().ClaimTransport(code);
}

std::vector<NodeRelayStatus> ConversationsHub::NodeRelays() {
  NodeRelaysWorkflow* const workflow = relays_.NodeRelays().Workflow();
  return workflow ? workflow->Status() : std::vector<NodeRelayStatus>{};
}

Roe<void> ConversationsHub::AddOurRelay(const std::string& typed) {
  return relays_.Add(typed);
}

Roe<void> ConversationsHub::RemoveOurRelay(const std::string& origin) {
  return relays_.Remove(origin);
}

Roe<void> ConversationsHub::MakeOurRelayPreferred(const std::string& origin) {
  return relays_.MakePreferred(origin);
}

Roe<LinkOffer::Shown> ConversationsHub::BeginLinkOffer() {
  return own_account_.BeginLinkOffer();
}

void ConversationsHub::ForgetLinkOffer() {
  own_account_.ForgetLinkOffer();
}

Roe<void> ConversationsHub::CheckCanLinkDevice() {
  return own_account_.CheckCanLinkDevice();
}

Roe<std::string> ConversationsHub::LinkOfferCode(const std::string& scanned_or_pasted) {
  return own_account_.LinkOfferCode(scanned_or_pasted);
}

Roe<ByteVector> ConversationsHub::SealLinkReply(const std::string& scanned_or_pasted) {
  return own_account_.SealLinkReply(scanned_or_pasted);
}

Roe<void> ConversationsHub::ImportLinkReply(const std::string& scanned_or_pasted, const SecretText& pin) {
  return own_account_.ImportLinkReply(scanned_or_pasted, pin);
}

Roe<std::string> ConversationsHub::OwnContactLocator() {
  return own_account_.OwnContactLocator();
}

Roe<std::string> ConversationsHub::OwnContactCardFile() {
  return own_account_.OwnContactCardFile();
}

Roe<ThreadMessage> ConversationsHub::ShareContact(const std::string& thread_id, const std::string& contact_id) {
  return ShareContactStaged(thread_id, contact_id).message;
}

ContactShareResult ConversationsHub::ShareContactStaged(const std::string& thread_id, const std::string& contact_id) {
  ContactShareResult result;
  ContactCardExchange* const cards = known_people_.Cards();
  if (!IsInitialized() || cards == nullptr || !mesh_messaging_) {
    result.message = Error("Messaging not ready");
    return result;
  }
  auto card = cards->CardFor(contact_id);
  if (!card) {
    result.message = card.error();
    result.failed_at = ContactShareStage::Card;
    return result;
  }
  auto thread = store_->GetThread(thread_id);
  if (!thread || !*thread) {
    result.message = Error("Thread not found");
    return result;
  }
  SendRelayOptions opts;
  opts.content_type = ChatContentType::ContactCard;
  opts.payload_json = ChatPayloadCodec::ContactCardFieldsToJson(*card);
  result.message = (*thread)->kind == ThreadKind::Group
                       ? mesh_messaging_->SendGroupMessage(thread_id, card->display_name, opts)
                       : mesh_messaging_->SendUserMessage(thread_id, card->display_name, opts);
  return result;
}

core::IDirectoryBackend& ConversationsHub::Directory() {
  return relays_.Directory();
}

DirectoryShadowCache& ConversationsHub::DirectoryShadows() {
  return *directory_shadows_;
}

PeerDisplayResolver& ConversationsHub::PeerLabels() {
  return *peer_labels_;
}

std::shared_ptr<IRegistrationClient> ConversationsHub::Registration() const {
  return relays_.Registration();
}

std::string ConversationsHub::OwnAccountId() const {
  auto identity = identity_ ? identity_->Get() : Roe<LocalIdentity>(Error("no identity"));
  return identity ? identity->account_id : std::string();
}

RegistrationHome ConversationsHub::PreferredRegistrationHome() const {
  return registrations_.PreferredRegistrationHome();
}

RegistrationPublishOpts ConversationsHub::RegistrationCard() {
  return own_account_.RegistrationCard();
}

std::shared_ptr<IBlobClient> ConversationsHub::BlobClient() const {
  return relays_.BlobClient();
}

std::shared_ptr<IPushDeviceClient> ConversationsHub::PushDevices() const {
  return relays_.PushDevices();
}

std::shared_ptr<IClientCompatClient> ConversationsHub::ClientCompat() const {
  return relays_.ClientCompat();
}

} // namespace pp::messaging
