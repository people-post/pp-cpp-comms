#pragma once

#include "messaging/types/ContactShareResult.h"

#include "content/CasStore.h"

#include "delivery/types/SystemControl.h"

#include "core/product/MeshConfig.h"
#include "conversation/types/GroupTypes.h"
#include "core/people/AccountStateCodec.h"
#include "account/hub/AccountLockerWorkflow.h"
#include "account/hub/KnownPeople.h"
#include "account/hub/OwnAccount.h"
#include "account/hub/ProviderRegistrations.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "core/people/AccountCard.h"
#include "core/people/LinkOffer.h"
#include "core/net/RegistrationClient.h"
#include "core/people/ProfileIdentityView.h"
#include "common/Module.h"
#include "messaging/hub/ContactActionDispatcher.h"
#include "account/hub/ContactRefreshWorkflow.h"
#include "account/hub/PeopleSearch.h"
#include "core/people/DirectoryShadowCache.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "conversation/types/IGroupRosterStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "conversation/GroupInviteGate.h"
#include "conversation/hub/GroupInviteLinkWorkflow.h"
#include "conversation/hub/GroupAssets.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "messaging/hub/HubGroupMembershipMessaging.h"
#include "messaging/hub/HubLifecycleListener.h"
#include "messaging/hub/HubPolicyPrefs.h"
#include "conversation/hub/RelayGrantPeers.h"
#include "conversation/NodeRelayChat.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/ProfileStores.h"
#include "messaging/types/IThreadMentionsStore.h"
#include "messaging/types/IThreadLocalPrefsStore.h"
#include "core/payment/PaymentPromiseInbound.h"
#include "pricing/InitiationBillingStore.h"
#include "common/Lifetime.h"
#include "core/types/NetworkChange.h"
#include "content/LargeTransferLane.h"
#include "messaging/FileAsk.h"
#include "messaging/hub/AgentInboundPorts.h"
#include "messaging/hub/MessageRouter.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/QueuedResend.h"
#include "core/net/BlobClient.h"
#include "core/net/HttpBlobClient.h"
#include "core/net/OrgBackendClientsImpl.h"
#include "core/net/OurRelaysStore.h"
#include "core/net/RelayPins.h"
#include "core/net/IPushDeviceClient.h"
#include "messaging/hub/HubNetworkOwner.h"
#include "messaging/hub/ChatFiles.h"
#include "messaging/hub/HubSettings.h"
#include "messaging/hub/RelayOwnerPay.h"
#include "delivery/BackendClientSet.h"
#include "delivery/hub/LinkStatus.h"
#include "delivery/hub/RelayAccess.h"
#include "core/net/RelayRegistrationsWorkflow.h"
#include "core/payment/PaymentPromiseStore.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include "messaging/types/Names.h"

namespace pp::content {
class NodeRelayStore;
} // namespace pp::content

namespace pp::delivery {
class IPeerSessionStore;
} // namespace pp::delivery

namespace pp::messaging {

class AttachmentFetchWorkflow;

/**
 * The senders whose files download by themselves: every listed contact not blocked, by its id and its account id. A
 * sender in an earlier set and not in a later one was removed or blocked: its queued automatic downloads go
 * (AttachmentFetchWorkflow::CancelQueuedFromSender).
 */
std::unordered_set<std::string> AutoDownloadSenders(const std::vector<Contact>& contacts);
std::vector<std::string> SendersNoLongerAutoDownloaded(const std::unordered_set<std::string>& before,
                                                       const std::unordered_set<std::string>& after);

/**
 * The hub's look at who sends files that download by themselves (UI thread): taken at Initialize and again after every
 * contacts change; a sender removed or blocked in between has its queued automatic downloads dropped.
 */
class AutoDownloadSenderWatch {
public:
  /** The senders now. A contacts list that cannot be read leaves none known: the next change then drops nothing. */
  void Reset(const ContactsStore& contacts);
  /** After a contacts change (a list that cannot be read changes nothing). */
  void OnContactsChanged(const ContactsStore& contacts, AttachmentFetchWorkflow* downloads);

private:
  std::optional<std::unordered_set<std::string>> senders_;
};

/**
 * App-only messaging composition root (also known as ConversationsCore).
 *
 * Ownership planes:
 * - **ConversationsCore (this class):** inbox/P2P/groups/router, policy timers, messaging's part of the mesh (its
 *   transports, attached and detached when the session says: AttachToMesh / DetachFromMesh).
 * - **The profile's stores and data objects (`ProfileData`):** the app's profile session's — the thread store, peer
 *   sessions, rosters, prefs, mentions, invite links, relay grants, kept cards, the content store, the address book,
 *   the identity, the pricing stores. The session opens them before Initialize and closes them after Shutdown; the hub
 *   borrows them in between (raw pointers, a share of the content store), hooks into them at Initialize and lets go of
 *   each at Shutdown where it once freed it. It frees none of them.
 * - **The session's runtimes (`SessionRuntimes`):** the profile session's for its whole life; the hub borrows them
 *   (references, from its construction to its end), sets their ports (what they read of messaging), opens and closes
 *   them with each profile at the steps of Initialize and Shutdown where it always did. An app calls each part itself:
 *   the hub hands none on (Runtimes, for messaging's own code, needs the owner's key). Their profile part — the
 *   peers' key resolver and the directory nicknames — the session opens before Initialize and closes after Shutdown;
 *   the hub borrows it in between (pointers). A hub built alone (a test's) owns runtimes of its own and opens and closes
 *   their profile part itself. They are:
 *   - **Our relays (`relays_`):** delivery's `RelayAccess` — the backend's clients, the relays this account uses and
 *     their identity pins, My relays and the push bindings. The hub answers its ports (a pin change re-issuing our
 *     card, messaging up, shutdown).
 *   - **The account's registrations (`registrations_`):** account's `ProviderRegistrations` (today at our relays) — the
 *     preferred relay's registration and our other relays'. RelayAccess asks it (AccountRegistrations); the hub answers
 *     its ports (our card, the identity, messaging up, the locker).
 *   - **Our own account (`own_account_`):** account's `OwnAccount` — our card (its relays, re-issuing and announcing
 *     it, getting it back from our relays), our devices and linking a device, the account locker and a restore from the
 *     recovery phrase, our profile. The hub answers its ports (the stores, the orchestrator's own card and sends, what
 *     the locker keeps of groups, cards and grants, the lifecycle).
 *   - **The people we know (`known_people_`):** account's `KnownPeople` (it does not reach OwnAccount) — our contacts
 *     and the peers whose cards we hold, kept fresh: the profiles' refresh and the contact page's Refresh, their
 *     photos, contact cards, the directory's lookup cards, where cards are asked. The hub lends it the people's data it
 *     reads (the address book, the kept cards, the key resolver: the session's) and answers its ports (the stores, the
 *     settings' directories, the orchestrator's card fetch and routes, the pages' redraw).
 *   - **The status line (`link_status_`):** delivery's `LinkStatus`, told the network and the relay's polls.
 *   - **The system-control registry (`system_controls_`):** the hub binds messaging's and pricing's families; the
 *     session hands the same registry to calls.
 *   - **People's key stores and resolver, the directory nicknames** (`signing_key_store_`, `account_keys_`,
 *     `directory_shadows_`; the KEM keys reach the hub through the resolver).
 * - **The mesh (MeshHost):** its owner's (the app's mesh owner, which builds it for the profile's role and holds its
 *   mechanics); the profile session brings it up and stops it (its mesh part) at the points the hub reports, and
 *   decides on it (who may learn our address, the LAN, the ephemeral listen). The hub reads it through `HubNetworkOwner`
 *   (the running host, reachability, the records' network it builds) and keeps the settings it publishes from (MeshSettings).
 * - **Its one listener (`HubLifecycleListener`):** the profile session, which runs the features riding the profile as
 *   its participants, messaging being one of them. The hub reports the points of its lifecycle (stores opened,
 *   messaging built, the mesh's points, teardown) to it, at the points, threads and order it always drove its
 *   participants, and lends messaging (the orchestrator, the router, the groups, the inbox); the profile's stores and
 *   runtimes are the session's, the mesh and its neutral objects the mesh owner's. It never names them.
 *
 * UI/tools talk through ConversationsFacade / ports, or to a part itself — not Hub accessors.
 * Profile secrets + identity DEK registration remain injected (`BindSecrets`).
 */
class ConversationsHub : public Module {
public:
  /** Hot-reloadable network / mesh slice, projected by the app from its config. */
  struct NetworkConfig {
    /** The whole mesh slice as the app now has it (normalized): a mesh change applies all of it. */
    MeshConfig mesh;
    ServiceEndpointConfig relay;
    DirectoryConfig directory;
    ServiceEndpointConfig registration;
    bool node_enabled = true;
    bool circuit_relay = false;
    bool media_relay = true;
    bool dht = false;
    bool prefer_contacts_for_routing = true;
    mesh::DirectAudience direct_connections = mesh::DirectAudience::Contacts;
    bool trusted_relays_only = false;
    bool reachable_without_relay = false;

    bool operator==(const NetworkConfig& other) const {
      return relay.base_url == other.relay.base_url && directory == other.directory &&
             registration.base_url == other.registration.base_url && node_enabled == other.node_enabled &&
             circuit_relay == other.circuit_relay && media_relay == other.media_relay && dht == other.dht &&
             prefer_contacts_for_routing == other.prefer_contacts_for_routing &&
             direct_connections == other.direct_connections && trusted_relays_only == other.trusted_relays_only &&
             reachable_without_relay == other.reachable_without_relay;
    }
    bool operator!=(const NetworkConfig& other) const { return !(*this == other); }
  };

  using PolicyPrefs = HubPolicyPrefs;

  /** Push / OS notification preference projected from ProfilePreferences. */
  struct NotificationPrefs {
    bool show_notifications = true;
    /** Stay connected in the background (opt-in). */
    bool stay_connected = false;

    bool operator==(const NotificationPrefs& other) const {
      return show_notifications == other.show_notifications && stay_connected == other.stay_connected;
    }
    bool operator!=(const NotificationPrefs& other) const { return !(*this == other); }
  };

  /** A hub built alone (a test's, a tool's): it owns runtimes of its own and stands in for the session for them. */
  ConversationsHub();
  /**
   * The app's: on the profile session's runtimes, borrowed for the hub's life; they must outlive it.
   * The hub sets their ports here and takes them (and its other hooks on them) off when it goes.
   */
  explicit ConversationsHub(SessionRuntimes& runtimes);
  /** Shutdown, then the hub's ports and hooks come off the runtimes (they outlive it). */
  ~ConversationsHub();

  /**
   * Core inbox/AI on the profile's stores — profile vault unlock is separate (ProfileSecretsEngine). `profile`: opened
   * by the app's profile session (ProfileData::Open, then its runtimes' profile part: SessionRuntimes::OpenProfile),
   * borrowed until Shutdown; both must outlive Shutdown. When it fails (the listener refused the stores) the profile's
   * stores stay borrowed, but what it opened of the runtimes is closed again and the identity let go of.
   */
  Roe<void> Initialize(const HubSettings& settings, ProfileData& profile);
  /**
   * Stops messaging and frees it, and lets go of the profile's stores and the runtimes' profile part (the session
   * closes them after this). Called once the runtime has quiesced (AppRuntime::QuiesceForTeardown), so no
   * EnsureMessagingReady is under way on a worker. One that is all the same is waited for before anything goes (given
   * up at its last look, if it has not passed that: RequestShutdown), and said in the log as an error: the workers'
   * other steps were not waited for either. What is waited for is reads and writes of the profile's stores (the kept cards'
   * first read among them) and the listener's own points. None waits for the network.
   */
  void Shutdown();
  /**
   * Quit when the runtime teardown quiesce timed out: persist stores but free nothing
   * (running tasks may still touch them).
   */
  void FlushForExit();
  bool IsInitialized() const { return initialized_; }

  /**
   * Mark app shutdown. No bring-up begins after it, and an EnsureMessagingReady in flight is given up if it has not
   * passed its last look for a close, after the local stack. Call before the runtime's quiesce and Shutdown. The
   * listener hears OnShutdownRequested (what rides the hub unblocks its waits) before the mesh is told to stop. Any thread. The
   * app asks it of the session.
   *
   * It frees nothing, and neither does a bring-up it gives up: messaging's objects are built by Initialize and freed by
   * Shutdown alone, once the runtime has quiesced, so a step of theirs on a worker always finds them.
   *
   *   asked during                         | what is left                                            | freed by
   *   EnsureMessagingReady, before its     | given up: Initialize's objects and the router, not      | Shutdown
   *     last look, after the local stack   |   ready, no timer runs, no mesh was asked for           |
   *   EnsureMessagingReady, after it       | ready, with its timers and the mesh asked for, as when  | Shutdown
   *                                        |   asked after                                           |
   *   AttachToMesh (the mesh runs)         | ready and attached, as when asked after                 | Shutdown
   *
   * From the moment messaging is ready the request changes nothing of it: it runs until Shutdown.
   */
  void RequestShutdown();
  /**
   * Undo RequestShutdown when the teardown was abandoned (profile reset quiesce timed out): messaging goes on with the
   * objects it had. One whose bring-up was given up is not ready: EnsureMessagingReady again.
   */
  void CancelShutdownRequest();

  /**
   * App-owned profile vault/DEK service, bound by the session. Bind before EnsureMessagingReady. The DEK consumers are
   * registered at Initialize and unregistered at Shutdown, at points whose order matters (the peer blob service goes
   * when the mesh stops).
   */
  void BindSecrets(ProfileSecretsEngine& secrets);

  /**
   * Local messaging stack ready (vault unlocked, identity loaded, relay-capable
   * orchestrator). Does **not** imply Amp mesh is up — see IsMeshReady().
   */
  bool IsMessagingReady() const { return messaging_ready_; }

  /** Amp mesh underlay running and attached after async bring-up. */
  bool IsMeshReady() const { return mesh_ready_; }

  /**
   * Requires ProfileSecretsEngine unlocked; loads identity and builds the **local**
   * messaging stack, then schedules Amp mesh start off the critical path.
   * Returns once messaging_ready_ is set (cover / unlock_in_progress may clear).
   */
  Roe<void> EnsureMessagingReady();

  InboxController& Inbox();
  /** Per-thread local settings (pin / mute / archive); device-only, not part of the chat protocol. */
  IThreadLocalPrefsStore& ThreadPrefs();
  /** Unread mentions of this account per thread; null until the stores open. */
  IThreadMentionsStore* ThreadMentions();
  MeshDeliveryOrchestrator& MeshMessaging();
  /**
   * The groups' workflow, from Initialize until Shutdown, for the hub's own bring-up and teardown. Every other caller,
   * the UI included, uses WithGroups: a Shutdown may reset the workflow under it.
   */
  GroupMembershipWorkflow& Groups();
  /**
   * `step` with the groups' workflow, on the caller's thread (any), while the groups are open: from Initialize until a
   * Shutdown begins. Whether it ran: not when they are not open. Shutdown waits for a step under way before the
   * workflow goes, so a step never meets it reset or half torn down.
   */
  bool WithGroups(const std::function<void(GroupMembershipWorkflow&)>& step);
  /** Invite links (making, answering joins, joining); null until messaging is up. */
  GroupInviteLinkWorkflow* GroupLinksOrNull() { return group_links_.get(); }
  /**
   * k5: the device's network changed (any thread; the session's network watch calls it, tests may too). The session
   * hears it first (the mesh re-validates its links and addresses; calls re-anchor / retry their upgrade), then
   * messaging: the status line, our relays and card, the downloads' kind of network.
   */
  void OnLocalNetworkChanged(const NetworkChange& change);

  /**
   * The hub's one listener (non-owning; the profile session): set before Initialize, cleared (nullptr) after Shutdown,
   * before it goes. It hears the hub's lifecycle points (HubLifecycleListener); read from any thread.
   */
  void SetLifecycleListener(HubLifecycleListener* listener);

  // --- Lent to what rides the hub (through the session) ---------------------
  /** Null until a messaging stack is built (and after it is dropped). */
  MeshDeliveryOrchestrator* MeshMessagingOrNull() { return mesh_messaging_.get(); }
  /** The session's system-control registry (SessionRuntimes): the hub binds its families there. */
  SystemControlRegistry& SystemControls() { return system_controls_; }
  /** The group rosters (from stores open to hub teardown; null outside that). */
  IGroupRosterStore* GroupRosterOrNull() { return group_roster_; }
  /** The groups' pictures; null before messaging is built, and in an app that keeps none. Any thread. */
  std::shared_ptr<GroupAssets> GroupPictures() const;
  /** The picture a group shows changed (its id). Any thread. nullptr: none. */
  void SetOnGroupPictureChanged(std::function<void(const std::string& group_id)> callback);
  /** The profile's content store (private and public objects; Me → Storage), from Initialize to teardown. */
  std::shared_ptr<CasStore> Content() const { return content_; }
  const std::string& ProfileId() const { return profile_id_; }

  // --- The mesh: the session brings it up and stops it ------------------------------------------------------
  /** The settings' mesh slice as the hub holds it (Initialize's, then Apply's). The hub's thread (and the bring-up's). */
  const MeshConfig& MeshSettings() const { return config_.mesh; }
  /** The settings' directory providers (Initialize's, then Apply's). */
  const DirectoryConfig& DirectorySettings() const { return config_.directory; }
  /** Shutdown was asked (RequestShutdown, Shutdown) and not undone: no bring-up may begin. Any thread. */
  bool ShutdownRequested() const { return shutdown_requested_.load(std::memory_order_acquire); }
  /**
   * The session's mesh bring-up finished (UI): unless shutdown was asked or messaging is not ready (false, nothing
   * done), messaging attaches its transports to the running mesh (AttachAmpMessagingStack), says whether the mesh is
   * ready (IsMeshReady) and tells the app (SetOnMeshReady).
   */
  bool AttachToMesh();
  /**
   * The mesh is stopping (the session's StopMesh): messaging's Amp transports let go of it, before it stops. It waits
   * for an inbound envelope being handled on a worker (the receive path and every callback it makes, the app's
   * included: SetOnMessagesChanged and the others the facade lists), so the caller holds no lock such a callback takes,
   * and no such callback waits for the caller's thread. The hub itself holds no lock here.
   */
  void DetachFromMesh();
  MessageRouter& Router();
  ContactActionDispatcher& Actions();
  bool HasRouter() const { return router_ != nullptr; }
  IThreadStore& Store();
  ContactsStore& Contacts();
  IdentityStore& Identity();
  /** The peer sessions (null before messaging is ready). */
  IPeerSessionStore* PeerSessions();
  ProfileSecretsEngine* Secrets();
  /** Share contact `contact_id` into chat `thread_id` as a contact card. */
  Roe<ThreadMessage> ShareContact(const std::string& thread_id, const std::string& contact_id);
  /** ShareContact, saying where it stopped (the card could not be had, or the send failed). */
  ContactShareResult ShareContactStaged(const std::string& thread_id, const std::string& contact_id);
  /** The session's parts, for messaging's own code that rides the hub (the facade, the pages' ports). The owner's. */
  SessionRuntimes& Runtimes(const OwnerKey&) { return runtimes_; }
  DirectoryShadowCache& DirectoryShadows();
  PeerDisplayResolver& PeerLabels();
  /** The profile's Account ID (empty before the identity reads). Any thread. */
  std::string OwnAccountId() const;
  /**
   * Paying the owner of a node relay: what the relay answers and its line in the chat, in one call. For the app's
   * composition root, which hands it to the pages beside the session's four parts.
   */
  RelayOwnerPay& OwnerPay() { return owner_pay_; }
  /** The chats' files: sends, downloads, asks. For the app's composition root too, handed out in the same bundle. */
  ChatFiles& Files() { return files_; }
  /** Profile data directory used for stores and client-compat cache. */
  const std::string& ProfileDataDir() const { return data_dir_; }
  /** `backends/{backend id}/` in the profile: what this device keeps of its backend's services. */
  const std::string& BackendDataDir() const { return backend_data_dir_; }
  /** Desktop Node "Help the network" posture (node_enabled → MeshRole::Node). */
  bool IsHelpNetworkEnabled() const;

  /**
   * The address book changed (a contact added, renamed, removed, blocked, or refreshed from its card or the
   * directory), whoever changed it: lists of people read it again. Runs on the thread that changed it.
   */
  void SetOnContactsChanged(std::function<void()> callback);
  /** Bytes the message databases take on disk (0: not known). Blocking: call on a worker. */
  uint64_t MessageStoreBytes() const;
  /**
   * "Delete for everyone": only our own message in a chat or group. Sends the retract, then deletes the
   * message here like "delete for me", then (best effort) the uploaded copy on the relay. Blocking: call
   * off the UI thread.
   */
  Roe<void> DeleteMessageForEveryone(const std::string& thread_id, const std::string& message_id);
  /**
   * Edit our message `message_id` to `new_text`, as tapped at `tapped_at_ms`: checked (CanEditMessage at that time),
   * sent as an `edit` annotation stamped no earlier than the tap (EditSendTime), then applied here at once. Unchanged
   * text sends nothing. Returns the message as it is now. The edit's row stays, marked failed, when its send fails
   * after it was stored (the message shows the red mark; ResendEdit sends it again).
   */
  Roe<ThreadMessage> EditMessage(const std::string& thread_id, const std::string& message_id,
                                 const std::string& new_text, int64_t tapped_at_ms);
  /**
   * The red mark on an edited message of ours, tapped: its edit that did not go out (the one it carries) is sent again
   * as a new edit with the same words and the same send time, and the unsent one goes. Returns the new edit's row.
   */
  Roe<ThreadMessage> ResendEdit(const std::string& thread_id, const std::string& message_id);
  /**
   * The red mark of our message `message_id` tapped: it is sent again as itself
   * (MeshDeliveryOrchestrator::ResendStoredMessage), unless what it carries is known to be gone from the server (its
   * share link past the relay's file lifetime, or missing from our files there). Off the caller's thread; `on_done`
   * on a worker. An error: not sent (not one that can be, or its send failed).
   */
  void ResendMessageAsync(const std::string& thread_id, const std::string& message_id,
                          std::function<void(Roe<StoredResendAnswer>)> on_done);
  std::string IdentityIconLocalPath(const std::string& identity);
  void SetOnPeerIconsChanged(std::function<void()> callback);
  InitiationBillingStore* InitiationBilling() const { return initiation_billing_; }
  PaymentPromiseStore* PaymentPromises() const { return payment_promises_; }

  void Apply(const NetworkConfig& config);
  void Apply(const PolicyPrefs& prefs);
  void Apply(const NotificationPrefs& prefs);

  /**
   * Who builds the mesh for the profile's role and frees it (the app's mesh owner); set before Initialize, outlives the
   * hub's Shutdown. None: no mesh, relay messaging only.
   */
  void SetMeshOwner(HubNetworkOwner* owner) { mesh_owner_ = owner; }
  /** What the app runs on (the app's to know): a phone is always a mesh client and is reached by push. */
  struct Host {
    bool mobile = false;
    bool desktop = true;
  };
  /** Set before Initialize. */
  void SetHost(Host host) { host_ = host; }
  const Host& HostKind() const { return host_; }
  /** The endpoints an empty config entry falls back to (the app's platform defaults); set before Initialize. */
  void SetBackendDefaults(BackendClientSet::Endpoints defaults);
  /**
   * Whether this device is in the live session `session_id` right now with `inviter` in it (the app's to say: the
   * session's participants ride the hub, messaging never names them). A stranger's group invite made there may reach
   * us. Set before Initialize; any thread.
   */
  void SetInLiveSessionQuery(GroupInviteGate::InLiveSessionFn query) { in_live_session_ = std::move(query); }
  /**
   * The group invites made during the live session `session_id` still waiting here, oldest first (none before unlock).
   */
  std::vector<GroupInviteGate::InviteInSession> GroupInvitesInSession(const std::string& session_id) const;

  /**
   * The status line's state: the OS network and the relay's last poll, combined — delivery's LinkStatus (the
   * session's), which the hub tells the network and the relay's polls.
   * The callback fires on a change only (any thread: the OS monitor, the poll worker, the coordinator timer).
   * Set before StartNetworkWatch; nullptr clears it.
   */
  using LinkState = LinkStatus::State;
  static constexpr std::chrono::milliseconds kLinkUnknownGrace = LinkStatus::kUnknownGrace;
  void SetOnLinkStateChanged(std::function<void(LinkState)> callback) {
    link_status_.SetOnChanged(std::move(callback));
  }
  LinkState CurrentLinkState() const { return link_status_.Current(); }
  /** The relay health reported by the orchestrator's poll worker (public so a test can feed it). */
  void OnRelayPollChanged(MeshDeliveryOrchestrator::RelayPollState health);
  /** Test seam: how the 5 s "no poll result yet" timer is scheduled (default: AppRuntime coordinator one-shot). */
  void SetLinkGraceScheduler(std::function<void(std::chrono::milliseconds, std::function<void()>)> scheduler) {
    link_status_.SetGraceScheduler(std::move(scheduler));
  }
  /** -1 = no report yet, 0 = offline, 1 = online. */
  int NetworkOnline() const { return link_status_.NetworkOnline(); }

  void BindAgentInbound(AgentInboundPorts ports);
  PeerSigningKeyStore& SigningKeys();

  /** Idle sweep / session policy tick (coordinator ~1s). Amp UDP is MeshHost MeshPump. */
  void TickMesh();
  /** Drop cold peer connections (Android background): the session re-evaluates the mobile ephemeral listen. */
  void SuspendMeshColdPeers();
  /** The app went to the background / came back (AppLifecycle): the mesh follows. */
  void OnAppBackground();
  void OnAppForeground();

  void SetOnMessagingReady(std::function<void()> callback);
  /** Fired on UI thread when async mesh bring-up finishes (success or soft-fail). */
  void SetOnMeshReady(std::function<void()> callback);
  /**
   * An urgent wake (an opaque push, BackgroundSyncScheduler::ConsumeUrgentWake) for a participant riding the hub: told
   * on the UI thread, before the inbox syncs. Set by the app (its calls' screen); nullptr clears it.
   */
  void SetOnParticipantWake(std::function<void()> callback);
  /**
   * A device of `account_id` was unlinked: its newest card no longer lists it (ours included, on every device of ours
   * that learns the card; never for this device itself). Told on a worker, once per card. Set by the app before
   * messaging starts (its calls: a live call's key moves on); nullptr clears it.
   */
  void SetOnAccountDevicesRemoved(std::function<void(const std::string& account_id)> callback);
  /**
   * What this device keeps of `account_id`'s card changed: its keys, nickname, issue time or devices, the first card kept
   * for it too, whichever way the card came (a message, the directory, a contact card). Our own account's card too (a
   * device of ours added or taken off). Never for a card that changed nothing, nor when the kept cards are only read.
   *
   * Set by the app on the hub's thread, before Initialize or after; nullptr clears it, and so does Shutdown. Each waits
   * for a call under way, so the callback must not wait for the hub's thread. For the callback:
   * - Each card that changed something is a call of its own, on a worker. Two may run at once and in any order: it is
   *   safe for that, and it reads the cards as they are now, not as they were when the call was made.
   * - A card kept before it was set is not told: an app that sets it after Initialize reads the kept cards once, after
   *   setting it.
   * - An account may change its card as often as it likes, and each change kept is a call: it is cheap, or gathers calls.
   */
  void SetOnKeptCardChanged(std::function<void(const std::string& account_id)> callback);

  /** L4: PeerId-only OK when Amp address book has a dial path (or relay / pasted ma). */
  bool IsContactReachable(const Contact& contact) const;

private:
  /** The kept cards tell the app's callback (SetOnKeptCardChanged) from now on; no callback, no cards: none. */
  void ListenToKeptCards();
  /** The router with its stored "don't ask again" port bound to the thread prefs. */
  std::unique_ptr<MessageRouter> MakeRouter();
  /** Bind the billing and payment-promise families (after the signing-key resolver exists). */
  void BindPricingFamilies();
  /** The member check's request / reply on the control lane (bound once the workflow exists). */
  void BindGroupRosterSyncFamily();
  /** Answers other accounts' devices asking for a copy they never got. */
  void BindCopyAskFamily();
  /** Answers another account's ask for our newer card. */
  void BindCardAskFamily();
  /** Our other devices' features, told on the control lane, for our card (OwnAccount). */
  void BindDeviceFeaturesFamily();
  /** The relay grants: their store, who is granted, the relay client's hooks, the lane family. */
  void WireRelayGrants();
  /** Issue or renew the grant of every granted peer that needs one; stop the blocked ones'. On a worker. */
  void SweepRelayGrantsSoon();
  /** Join requests, previews, refusals and confirms by invite link, on the control lane. */
  void BindGroupLinkJoinFamily();
  /** Account signing keys through the directory resolver (promise signatures). */
  AccountSigningKeyLookup AccountSigningKeys() const;
  void InstallOrgBackendClients(const HubSettings& settings);
  void UpdateOrgBackendClients(const HubSettings& settings);
  /**
   * The kept cards' readers: the directory's lookup cards kept (KnownPeople's), a stranger's price read from its card
   * (pricing's: messaging's).
   */
  void WireCardReaders();
  void UnwireCardReaders();
  /** Our relays to messaging: the inboxes it polls, the sender, the origins, and registration. */
  void WireOurRelays();
  void WireRelayAuthSigner();
  /** The identity the relay signer signs with (identity_'s: set with it, cleared before it goes). Waits for a signing. */
  void SetSigningIdentity(IdentityStore* identity);
  /** WithGroups runs nothing more, and a step under way has finished (another thread's). */
  void CloseGroups();
  /** The listener now (null: none); any thread. */
  HubLifecycleListener* Listener() const { return listener_.load(std::memory_order_acquire); }
  /** The running mesh (the owner's), or null. Any thread. */
  /** The network the owner runs is up (HubNetworkOwner::Running). */
  bool NetworkRuns() const;
  /** A contact removed or blocked since the last look: its queued automatic downloads go. UI thread. */
  void DropDownloadsOfGoneContacts();
  void NotifyMessagingBuilt();
  void NotifyPolicyPrefs(const PolicyPrefs& prefs);
  /**
   * The status line's relay health port, bound to the orchestrator just built (its delivery's health) / taken off before
   * the orchestrator goes (under the status line's lock: a report on another thread in progress finishes first).
   */
  void BindLinkStatus();
  void UnbindLinkStatus();
  /** The messaging objects (orchestrator, groups, actions) over the open stores (Initialize's); the listener told. */
  void BuildMessagingObjects();
  /** EnsureMessagingReady's work. */
  Roe<void> BringUpMessaging();
  /** Unlock: the relay-capable stack built at Initialize ready to use. */
  Roe<void> BuildLocalMessagingStack();
  /** Attach Amp links from the running mesh to the orchestrator. */
  Roe<void> AttachAmpMessagingStack();
  void NotifyMessagingReady();
  void NotifyMeshReady();

  void NotifyPeerIconsChanged();

  void StartCoordinatorTimers();
  void StopCoordinatorTimers();
  /** Both constructors: `own` for a hub built alone, else `borrowed` (the session's). */
  ConversationsHub(std::unique_ptr<SessionRuntimes> own, SessionRuntimes* borrowed);
  /** ~ConversationsHub's: the ports and hooks the hub set on the runtimes come off (they outlive it). */
  void UnhookRuntimes();

  /** The runtimes of a hub built alone (first: they go after everything of the hub's); none: the session's. */
  std::unique_ptr<SessionRuntimes> own_runtimes_;
  /**
   * The session's runtimes (SessionRuntimes; or own_runtimes_), for the hub's whole life: they outlive it. The hub sets
   * their ports at construction and takes them off when it goes (~ConversationsHub).
   */
  SessionRuntimes& runtimes_;
  /** System-control families features bind (the hub's, pricing's, the call stack's): read by receive threads. */
  SystemControlRegistry& system_controls_;
  /** Peers' keys as last resolved; cleared when the session closes a profile. */
  PeerSigningKeyStore& signing_key_store_;
  /**
   * Our relays (delivery's RelayAccess): the backend's clients (the preferred relay's, the directory, our other
   * relays'), My relays and the pins. Opened at Initialize (OpenOurRelays); its workflows close first at Shutdown, its
   * clients near the end (after what holds them: the locker, the orchestrator's sender, the actions' directory, the
   * directory nicknames).
   */
  RelayAccess& relays_;
  /**
   * The account's registrations (account's ProviderRegistrations): the preferred relay's and our other relays'. Opened
   * at Initialize after our relays; closed at Shutdown, after My relays and before the identity goes.
   */
  ProviderRegistrations& registrations_;
  /**
   * Our own account (account's OwnAccount): our card, our devices and linking, the account locker (on the backend's
   * locker client) and a restore, our profile. Its locker closes at Shutdown before the identity it seals with goes;
   * the rest after the people we know.
   */
  OwnAccount& own_account_;
  /**
   * The people we know (account's KnownPeople): contacts and the peers whose cards we hold, kept fresh. Our relays'
   * directory card hook holds it from WireCardReaders to Shutdown's UnwireCardReaders; the people's data it reads (the
   * address book, the kept cards, the key resolver) are the session's, let go of at Shutdown after its Close.
   */
  KnownPeople& known_people_;
  /**
   * The status line state: the OS network + our preferred relay's health (delivery's LinkStatus), across messaging
   * sessions; its port resets the orchestrator's health copy (bound to each orchestrator while it lives:
   * BindLinkStatus). Its grace timer stops at Shutdown.
   */
  LinkStatus& link_status_;

  std::string data_dir_;
  std::string backend_data_dir_;
  std::string profile_id_;
  HubSettings config_; // UI (the hub's thread)
  /** The policies in force (from the settings, then Apply). */
  PolicyPrefs policy_;
  AgentInboundPorts agent_inbound_;
  ProfileSecretsEngine* secrets_ = nullptr;

  // --- ConversationsCore stores (borrowed: the session's ProfileData) / HTTP / inbox -----------------
  // From Initialize to Shutdown; null outside that (each is let go of at Shutdown where the hub once freed it).
  IThreadStore* store_ = nullptr;
  ContactsStore* contacts_ = nullptr;
  IdentityStore* identity_ = nullptr;
  /**
   * What the relay signer signs with, shared with it (our relays' clients may hold it past the hub): the identity under a
   * lock each signing holds (shared), so clearing it waits for one in progress and none reaches it after.
   */
  struct SigningIdentity {
    std::shared_mutex mu;
    IdentityStore* identity = nullptr;
  };
  std::shared_ptr<SigningIdentity> signing_identity_ = std::make_shared<SigningIdentity>();
  InitiationBillingStore* initiation_billing_ = nullptr;
  PaymentPromiseStore* payment_promises_ = nullptr;
  IPeerSessionStore* psk_store_ = nullptr;
  IControlLaneSeenStore* control_lane_seen_ = nullptr;
  /** The relay grants we hold and gave (profile.db). */
  IRelayGrantStore* relay_grants_ = nullptr;
  /** Who we give a grant: contacts not blocked, members of our groups. */
  std::unique_ptr<RelayGrantPeers> grant_peers_;
  /** A node relay in the 1:1 chat with its owner or invitee: the invite's lines, the invitee's Local pay lines. */
  std::unique_ptr<NodeRelayChat> node_relay_chat_;
  /** Paying a relay's owner, with its lines in the chat above. */
  RelayOwnerPay owner_pay_{relays_.NodeRelays(), [this]() { return node_relay_chat_.get(); }};
  /** Renews the grants in time (and issues missing ones) while messaging runs. */
  uint64_t relay_grant_timer_id_ = 0;
  static constexpr int64_t kRelayGrantSweepIntervalMs = 6LL * 60 * 60 * 1000;
  /** Initialize's step: our relays (relays_.Open: the pins, My relays), then our other relays' registrations. */
  void OpenOurRelays(const HubSettings& settings);
  /**
   * Initialize failed (a listener refused the stores): what it opened of the runtimes closes, in Shutdown's order, and
   * the identity is let go of, so nothing of the runtimes holds the profile's identity until the next Initialize.
   */
  void CloseRuntimesOfAFailedInitialize();
  /** RelayAccess' ports: what of the hub (the pins settled, messaging up) it reads, and the account's registrations. */
  RelayAccess::Ports RelayAccessPorts();
  /** ProviderRegistrations' ports: what of the hub (our card, the identity, messaging up, the locker) it reads. */
  ProviderRegistrations::Ports ProviderRegistrationsPorts();
  /**
   * Initialize's step: the people we know open (the contact cards, the profile refresh and the contact page's Refresh,
   * and their hooks), and our own photo's sync.
   */
  void OpenContactCards();
  /**
   * BuildMessagingObjects' steps: what the account locker reads and takes of the hub's layers (groups, card floors,
   * relay grants; OwnAccount adds ours), and My relays' hooks on the orchestrator.
   */
  AccountLockerWorkflow::Sources LockerSources();
  void WireMyRelaysHooks();
  /** Shutdown's steps: the orchestrator's and the inbox's hooks into the hub go; the DEK consumers are unregistered. */
  void UnhookMessaging();
  void UnregisterDekConsumers();
  /** The hub's holders of the peer blob transport (key consumers, downloads) let go before it is detached or replaced. */
  void ReleaseTransportHolders();
  /** OwnAccount's ports: what of the hub (the stores, our own card and its sends, the locker, the lifecycle) it reads. */
  OwnAccount::Ports OwnAccountPorts();
  /** KnownPeople's ports: what of the hub (the stores, the directories, the card fetch and routes, the redraw) it reads. */
  KnownPeople::Ports KnownPeoplePorts();
  ChatFiles::Ports ChatFilesPorts();
  std::mutex contacts_changed_mu_;
  std::function<void()> on_contacts_changed_;
  /** UI thread: who sends files that download by themselves, at the last contacts change (taken at Initialize). */
  AutoDownloadSenderWatch auto_download_senders_;
  /** My relays' ports that are the account's (the main device, apply, the preferred registration, the announce). */
  MyRelaysWorkflow::Ports MyRelaysPorts();
  /**
   * Runs `task` on the hub's thread (UI) and waits for it; inline when already there. False when it was not taken
   * within 10 s, or before the hub shuts down: it then never runs.
   */
  bool RunOnHubThread(std::function<void()> task);
  /** Checks which other relays are due a registration while messaging runs. */
  uint64_t relay_registration_timer_id_ = 0;
  static constexpr int64_t kRelayRegistrationCheckIntervalMs = 60 * 1000;
  /** The stores encrypted at rest (the profile's data key goes to them). */
  std::vector<IDekConsumer*> at_rest_;
  /** The profile's (copies: they stay after Shutdown, as they always did). */
  std::function<uint64_t()> message_store_bytes_;
  IGroupRosterStore* group_roster_ = nullptr;
  IThreadLocalPrefsStore* thread_prefs_ = nullptr;
  /** Unread mentions of this account (their marker). */
  IThreadMentionsStore* thread_mentions_ = nullptr;
  std::unique_ptr<GroupInviteGate> group_invite_gate_;
  GroupInviteGate::InLiveSessionFn in_live_session_;
  /** The directory nicknames of strangers (the session's runtimes' profile part), from Initialize to Shutdown. */
  DirectoryShadowCache* directory_shadows_ = nullptr;
  std::unique_ptr<PeerDisplayResolver> peer_labels_;
  /** What the membership workflows send through (the orchestrator's sends and inbox); made and dropped with them. */
  std::unique_ptr<HubGroupMembershipMessaging> group_messaging_;
  std::unique_ptr<GroupMembershipWorkflow> group_membership_;
  /** The invite links this device made; may be null (a test's stores). */
  IGroupInviteLinkStore* invite_links_ = nullptr;
  IGroupMissedStore* group_missed_ = nullptr;
  IOwedCopyStore* owed_copies_ = nullptr;
  std::unique_ptr<GroupInviteLinkWorkflow> group_links_;
  /** The groups' pictures (an app without them gives no store). */
  IGroupAssetStore* group_asset_store_ = nullptr;
  /**
   * Their bytes: made after group_membership_ and closed before anything it asks goes; none without a store. Read on
   * any thread (GroupPictures: a roster changes on a worker), under group_picture_mu_.
   */
  std::shared_ptr<GroupAssets> group_assets_;
  mutable std::mutex group_picture_mu_;
  std::function<void(const std::string&)> on_group_picture_changed_;
  /** Account cards this device has checked and kept (people's PeerCards over profile.db's rows). */
  PeerCards* peer_cards_ = nullptr;
  WatchedPeerCards* watched_cards_ = nullptr;
  /**
   * A share of the profile's content store (the session's), lent to attachments and the blob transport (they may
   * outlive a teardown); dropped at Shutdown.
   */
  std::shared_ptr<CasStore> content_;
  /**
   * Peers' signing and KEM keys: kept cards, else the directory when one is configured (the session's runtimes'
   * profile part), from Initialize to Shutdown.
   */
  AccountKeyResolver* account_keys_ = nullptr;
  std::unique_ptr<InboxController> inbox_;
  /** The store at one of the relays a device may ask unasked (RelayAccess::StoreRelays), over HTTPS or Amp. Any thread. */
  std::shared_ptr<content::NodeRelayStore> StoreAt(const RelayId& relay_id);
  void BuildGroupAssets();
  void DropGroupAssets();
  /** Messages whose tap-resend (ResendMessageAsync) is being started: a second tap meanwhile sends nothing. */
  std::mutex tap_resends_mu_;
  std::set<std::string> tap_resends_;
  std::unique_ptr<MeshDeliveryOrchestrator> mesh_messaging_;
  std::unique_ptr<ContactActionDispatcher> actions_;
  std::unique_ptr<MessageRouter> router_;

  /** The one listener (the profile session), from before Initialize to after Shutdown; read from any thread. */
  std::atomic<HubLifecycleListener*> listener_{nullptr};

  // --- The mesh (the owner's; the session starts and stops it) ---------------------------------------------
  HubNetworkOwner* mesh_owner_ = nullptr;
  Host host_;
  std::function<void()> on_peer_icons_changed_;
  std::function<void()> on_messaging_ready_;
  std::function<void()> on_mesh_ready_;
  std::function<void()> on_participant_wake_;
  std::function<void(const std::string& account_id)> on_account_devices_removed_;
  std::function<void(const std::string& account_id)> on_kept_card_changed_;
  /** The calls of on_kept_card_changed_, on workers: ended before it is replaced or cleared. */
  pp::Lifetime kept_card_calls_;
  /** Written on the hub's thread, read by any (a worker asks before it goes on), as messaging_ready_ is. */
  std::atomic<bool> initialized_{false};
  /** EnsureMessagingReady's run: Shutdown waits for one under way. */
  pp::Lifetime bring_up_lifetime_;
  std::atomic<int> bring_ups_under_way_{0};
  /** WithGroups may run: set when Initialize built the groups, cleared (CloseGroups) before they go. */
  std::atomic<bool> groups_open_{false};
  /** The steps WithGroups runs: CloseGroups waits for one under way. */
  pp::Lifetime groups_lifetime_;
  /** The kept account cards are read once, after unlock (they live in the chat store). */
  bool kept_cards_loaded_ = false;
  std::atomic<bool> messaging_ready_{false};
  /** AppLifecycle listeners (OnAppBackground / OnAppForeground), removed at Shutdown. */
  uint64_t lifecycle_background_id_ = 0;
  uint64_t lifecycle_foreground_id_ = 0;
  /** Messaging's transports are attached to a running mesh (AttachToMesh); cleared when messaging goes. */
  bool mesh_ready_ = false;
  std::atomic<bool> shutdown_requested_{false};
  /** Grants the locker carried (a sync, a restore) into the grant store, each checked (RelayGrantCoordinator). Worker. */
  void TakeLockerGrants(const std::vector<AccountStateGrant>& grants, bool look_up_keys);
  /** How often the locker is synced while running (another device's contact edits arrive this way). */
  static constexpr int64_t kLockerSyncIntervalMs = 10 * 60 * 1000;
  uint64_t locker_sync_timer_id_ = 0;
  /**
   * Recreate the groups a restore brought back (OwnAccount keeps them), then check the members of every group still
   * checking.
   */
  void ResumeGroupRosterChecks();
  uint64_t hub_policy_timer_id_ = 0;
  /**
   * The chats' files. Last, so it is destroyed first: what it runs is stopped and joined in Shutdown() and the
   * destructor before anything it uses goes away.
   */
  ChatFiles files_{relays_, own_account_, system_controls_};
};

/** Preferred name for the app messaging assembler (borrows MeshHost; the profile session hears its lifecycle). */
using ConversationsCore = ConversationsHub;

} // namespace pp::messaging
