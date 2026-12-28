#pragma once

#include "core/net/AccountKeyResolver.h"
#include "core/people/OwnCards.h"
#include "account/ContactLocator.h"
#include "core/net/RegistrationClient.h"
#include "account/hub/AccountLockerWorkflow.h"
#include "account/hub/OwnDeviceFeatures.h"
#include "core/net/ProfileIconClient.h"
#include "core/people/AccountCard.h"
#include "core/people/AccountLocker.h"
#include "core/people/AccountStateCodec.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "core/people/LinkOffer.h"
#include "core/people/ProfileIdentityView.h"
#include "common/Module.h"
#include "core/base/Secret.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "account/types/Names.h"

namespace pp::delivery {
struct OwnerKey;
class RelayAccess;
} // namespace pp::delivery

namespace pp::core {
class ProfileSecretsEngine;
} // namespace pp::core

namespace pp::account {

class OwnProfileIconSync;
class ProviderRegistrations;

/**
 * Our own account (as agreed: one of account's two feature objects, which do not reach each other; other people are the
 * second): our card, our devices and linking a device, the account locker and a restore from the recovery phrase, and
 * our profile.
 *
 * Our card's data and rules are people's `OwnCards` (the orchestrator holds it; this asks it through Ports::own_cards):
 * this is what the account does with it — its relay list (our relays, preferred first, each pinned and in force),
 * re-issuing it and announcing it (to our contacts and siblings, our relays), getting it back from our relays'
 * directories when this device has none, and the card our registrations carry. Our devices (the main device keeps the
 * list; keeping the card signed is every listed device's): the list, renaming, taking one off, handing the main role
 * over, a new list, and who hears. Linking (the sealed QR handshake): the new device's one-time key, the main device's
 * checks and seal, the new device's import. The account locker (the recovery phrase is the root, an encrypted locker
 * any provider can hold): its lifecycle (AccountLockerWorkflow, built with messaging), its publish once a burst of
 * changes settles and what it reports, a restore from the phrase and what the restore brought back until messaging is
 * up to apply it. Our profile: the Me page's view, the nickname, our photo (and fetching it when another device of the
 * account set one) and our locator.
 *
 * What is not the account's reaches it through Ports its owner sets (the conversations hub, which owns one for its
 * lifetime, after our relays and the registrations, and forwards its calls to it): the profile's stores, the
 * orchestrator's own card and its sends (the device announce, the siblings' nudge), the kept cards and their floors,
 * where cards are asked, what the locker keeps of other layers (groups, card floors, relay grants) and the restore's
 * hand-offs to them, and the owner's lifecycle (open, messaging up, shutting down). It reads our relays (delivery's
 * RelayAccess) and asks the account's registrations (ProviderRegistrations) directly.
 *
 * Threads as the hub's: a method that blocks says so (a worker); the device list's listeners and the recovery's changes
 * run on any thread; what is posted goes to a worker (AppRuntime) and checks Ports::stopping when it runs.
 */
class OwnAccount : public Module {
public:
  /**
   * What the owner answers for it. Set once (SetPorts), before the profile opens; a port not set answers no / none —
   * but the identity and the address book are read as open where the hub's code read them so (behind its checks).
   */
  struct Ports {
    /** The owner shuts down (any thread): what is queued does nothing. */
    std::function<bool()> stopping;
    /** The profile is open (the hub initialized; its thread). */
    std::function<bool()> initialized;
    /** Messaging is up (any thread). */
    std::function<bool()> messaging_ready;
    /** The profile's identity (null: none open). Any thread. */
    std::function<IdentityStore*()> identity;
    /** The profile's address book (null: none open). Any thread. */
    std::function<ContactsStore*()> contacts;
    /** The profile's vault and DEK service (null: not bound). */
    std::function<ProfileSecretsEngine*()> secrets;
    /** Our own card (people's OwnCards, the orchestrator's; null before messaging is built and after it goes). */
    std::function<OwnCards*()> own_cards;
    /** The kept account cards (null outside the profile's lifetime). */
    std::function<AccountKeyResolver*()> account_keys;
    /** Where an account's stored card is asked: our relays, preferred first, then our other http directories. */
    std::function<std::vector<std::string>()> card_directories;
    /** Our newest card to these accounts (the control lane's device_list notice). A worker. */
    std::function<void(const std::vector<std::string>& accounts)> notify_contacts_of_devices;
    /** Our other devices look again at what we keep (our photo, the locker): the orchestrator's nudge. */
    std::function<void()> nudge_siblings;
    /** The kept cards' floors (people's PeerCards; null outside the profile's lifetime): a restore raises them. */
    std::function<PeerCards*()> peer_cards;
    /** This device's name as its system gives it (the locker's default for it). */
    std::function<std::string()> system_device_name;
    /**
     * What the locker keeps and takes of other layers (groups, the newest cards known, relay grants), as
     * AccountLockerWorkflow::Sources; OwnAccount sets our devices, this device's name and our relays itself.
     */
    std::function<AccountLockerWorkflow::Sources()> locker_sources;
    /** A restore's relay grants into the grant store, each checked (`look_up_keys`: the grantor's key looked up). */
    std::function<void(const std::vector<AccountStateGrant>& grants, bool look_up_keys)> take_grants;
    /** A restore's groups are recreated and every group still checking its members asks again (TakeRestoredGroups). */
    std::function<void()> resume_group_checks;
    /** Our photo changed here (fetched or cleared): the pages showing it redraw. Called on the UI thread. */
    std::function<void()> peer_icons_changed;
    /** A notice to our account's other devices on the control lane (the orchestrator's NotifyOwnDevices). */
    std::function<Roe<void>(const ThreadMessage& notice)> notify_own_devices;
  };

  /** `relays`: our relays; `registrations`: the account's registrations. Both outlive this. */
  OwnAccount(RelayAccess& relays, ProviderRegistrations& registrations);

  ~OwnAccount();

  // --- Our card ---------------------------------------------------------------------
  /** This device is the account's main one (or the account has no card yet). */
  bool IsMainDevice();
  /**
   * This device speaks for `device` of ours: it is that device, or the main one when our device list no longer lists
   * it (a replaced phone's asks go to the main device). Any thread.
   */
  bool SpeaksFor(const std::string& device);

  // --- Our devices --------------------------------------------------------------------
  /** The account's devices as this device knows them; the first is the master. */
  Roe<OwnDeviceList> OwnDevices();
  /** The account's device names as this device has them (locker `device_names`); filter by OwnDevices() to show. */
  std::vector<DeviceNameEntry> OwnDeviceNames();
  /**
   * Name a device of the account: this one, or — on the main device — another on the list; any other asker is
   * refused. An empty name (after NormalizeDeviceName) is a cancel: Ok, nothing written. Publishes to the locker.
   */
  Roe<void> RenameOwnDevice(const std::string& peer_id, const std::string& name);
  /** On the master: take another device off the account (revoke) and tell siblings and contacts. */
  Roe<void> RemoveOwnDevice(const std::string& peer_id);
  /** On the master: hand the role to another device of the account and tell siblings and contacts. */
  Roe<void> MakeMainDevice(const std::string& peer_id);
  /** This device is the account's only one (OwnCards::OnlyDevice); false before messaging is up. */
  bool OnlyDeviceOnAccount();
  /**
   * The person chose a new device list (no card of ours was found on our relays, OwnCards::StartFreshList): this
   * device's card holds only itself, as the master, and goes to our contacts and relays — the account's other devices
   * are signed out.
   */
  Roe<void> StartNewDeviceList();
  /**
   * A profile reset leaves our relays. On the account's only device (OwnCards::OnlyDevice) the account's registration
   * goes, at our other relays and then at the preferred one: off the directory, with every push binding; its mailbox is
   * gone. While another device is on the account (or that cannot be told) the registration stays, for the others: only
   * this device's push bindings go. It stays on the account's device list until the main device takes it off (no device
   * can take itself off, OwnCards::RemoveDevice). Blocks (HTTP).
   */
  Roe<void> LeaveRelaysOnReset();
  /** Our device list, or where getting it back stands, changed: read OwnDevices again. Runs on any thread. */
  void SetOnOwnDevicesChanged(std::function<void()> callback);
  /** A second listener to the same change (the Chats page's notice that this device was taken off). Null clears it. */
  void SetDeviceRemovedWatch(std::function<void()> callback);

  // --- The account locker and a restore ------------------------------------------------
  /**
   * Publish the account locker once a burst of changes settles; no-op before messaging or without a seed. Any thread.
   */
  void PublishAccountLockerSoon();
  /**
   * An account-locker sync ended: Synced when it completed (with changes or without), Failed when the locker could not
   * be read or written, CannotSync when it can never run in this state (no recovery seed, not registered, signed out).
   * Not called when it did not run for now (messaging not up yet). Runs on a worker thread.
   */
  void SetOnAccountSyncResult(std::function<void(AccountSyncResult)> callback);
  /** Our relays for the account locker, with the issue time of the card that lists them. Any thread. */
  AccountStateRelays LockerRelays() const;
  /**
   * Fresh install, before unlocking: the account back from its recovery phrase — its locker fetched by the phrase's
   * keys (it holds the relay binding, so no locker: no restore), the account imported from the seed as a link does (a
   * fresh DEK under `pin`, a fresh device list), the contacts put back; groups, card floors and the announce to
   * contacts follow once messaging is up, as for any restore. `saved_copies`: exported locker files' text — the newest
   * valid copy among them and the provider's is used.
   */
  Roe<void> RestoreFromRecoveryPhrase(const SecretText& phrase, const SecretText& pin,
                                      const std::vector<std::string>& saved_copies = {});
  /**
   * The account's recovery phrase, once `pin` proves to be this profile's PIN: an unlocked app is not enough, the
   * phrase is the whole account. nullopt when the account has no recovery seed (minted before recovery phrases). A
   * wrong PIN is a Pin-category error; "Messaging is not ready" when no profile is open.
   */
  Roe<std::optional<SecretText>> RecoveryPhrase(const SecretText& pin);
  /** Whether the account has a recovery phrase to show (needs the vault unlocked; false otherwise). */
  bool HasRecoveryPhrase();
  /** The account's state sealed as an exported locker file's text (the user keeps it). Messaging up. */
  Roe<std::string> ExportAccountCopy();

  // --- Our profile ------------------------------------------------------------------------
  /** Me → Profile projection (no LocalIdentity leak to settings UI). */
  ProfileIdentityView LoadProfileIdentityView();
  Roe<void> SaveProfileNickname(const std::string& nickname);
  /** Uploads an icon the app prepared (decoded, sized, encoded: PrepareProfileIconFromFile). */
  Roe<void> UploadProfileIcon(const PreparedProfileIcon& icon);
  Roe<void> ClearProfileIcon();
  /** Our own photo's local path when `identity` is our Account ID and messaging is up; empty otherwise. */
  std::string OwnIconLocalPath(const std::string& identity);
  /** This account's card, text form (`pp-card-v1:`): Account ID, nickname, devices, the preferred relay. */
  Roe<std::string> OwnContactLocator();
  /** The same as a `.ppcard` file, carrying this account's card. */
  Roe<std::string> OwnContactCardFile();

  // --- Linking a device -----------------------------------------------------------------
  /** New device: a fresh one-time key and the offer it shows (LinkOffer::Begin; the one before is wiped). */
  Roe<LinkOffer::Shown> BeginLinkOffer();
  /** New device: the person left the link page — the one-time key is wiped. */
  void ForgetLinkOffer();
  /**
   * Main device: whether it may link a device now (the main device, not signed out, with a card our relays keep for the
   * new device to fetch). Messaging up.
   */
  Roe<void> CheckCanLinkDevice();
  /** Main device: the 4 digits of the offer scanned or pasted (FindLinkPayload, ReadLinkOffer), once it may link. */
  Roe<std::string> LinkOfferCode(const std::string& scanned_or_pasted);
  /**
   * Main device, once the person saw the same digits on both: the reply sealing the account's seed to the offer, with
   * our preferred relay when it is not the deployment's. A device joining is expected for the link's window (OwnCards).
   */
  Roe<ByteVector> SealLinkReply(const std::string& scanned_or_pasted);
  /**
   * New device, before unlocking: the reply opened with the kept key; the account comes here from its seed with a DEK
   * of this device's (intent join), the bundle's relay becomes ours, and our card is asked of our relays. A relay that
   * does not answer now leaves the card to OwnCards' own asking. The key is wiped once the account is here.
   */
  Roe<void> ImportLinkReply(const std::string& scanned_or_pasted, const SecretText& pin);

  // --- The owner's: need the key (delivery/hub/OwnerKey.h), so no page can call them ---------------------------------
  void SetPorts(const OwnerKey&, Ports ports) { ports_ = std::move(ports); }
  /** The profile opens (`profile_data_dir`): our photo's sync from the directory (OwnProfileIconSync). */
  void Open(const OwnerKey&, const std::string& profile_data_dir);
  /**
   * The sync PublishAccountLockerSoon queues, now, on this thread (a worker: HTTP); the result goes to
   * SetOnAccountSyncResult's callback. Nothing before messaging is up.
   */
  void SyncAccountLocker(const OwnerKey&);
  /** Shutdown's: our photo's sync goes (with the contacts' workflows, before the kept cards). */
  void Close(const OwnerKey&);
  /**
   * Our card's relay list: our relays, preferred first, each pinned and in force (OwnCards::SetRelays). True when it
   * changed. The owner's thread.
   */
  bool SetCardRelays(const OwnerKey&);
  /** Our relays' pins settled (an Add, one not matching its address): the main device re-issues a card that changed. */
  void OnRelayPinsSettled(const OwnerKey&);
  /** Our card re-issued with what changed, sent to our contacts and siblings, and to our relays. Blocks (a worker). */
  void ReissueAndAnnounceCard(const OwnerKey&);
  /** register/finish's extras for this account: its current card, when it has one to give. */
  RegistrationPublishOpts RegistrationCard(const OwnerKey&);
  /**
   * Messaging built: a device just joined our list (we are the master) is announced to our contacts and the locker is
   * read. The owner's thread.
   */
  void WireDeviceJoined(const OwnerKey&);
  /**
   * Messaging built: a device without a card of its own gets it back from our relays' directories (our relays,
   * preferred first, then the org's; a relay not answering to its address is not asked). The owner's thread.
   */
  void WireOwnCardRecovery(const OwnerKey&);
  /** Asks our relays' directories for `account_id`'s stored card (blocks: a worker). */
  OwnCardAnswers AskOurRelaysForOwnCard(const OwnerKey&, const std::string& account_id) const;
  /** The network back, the app in front (any thread): a card of ours still to get back is asked for now. */
  void RetryOwnCardRecoverySoon(const OwnerKey&);
  /** Our card changed (the orchestrator's hook): our devices' listeners hear; a linked device follows its relays. */
  void OnOwnCardChanged(const OwnerKey&, const AccountCard& card);
  /**
   * What each of our devices can do, on our card (OwnDeviceFeatures): this device's bits are set before the first card
   * is asked for, a sibling's notice is applied here, and every change of our card is checked.
   */
  OwnDeviceFeatures& DeviceFeatures(const OwnerKey&) { return device_features_; }
  /** Our newest card, as kept, is checked for this device's bits now (at start; later each change checks it). */
  void CheckDeviceFeaturesSoon(const OwnerKey&);
  void NotifyOwnDevicesChanged(const OwnerKey&);
  /** Our newest card to every contact (the control lane's device_list notice): after a restore, a revoke. A worker. */
  void AnnounceOwnDevicesToContacts(const OwnerKey&);
  /** After the list changed here: sync the account locker (it brings the contacts), then announce to them. A worker. */
  void SyncLockerThenAnnounceOwnDevices(const OwnerKey&);
  /**
   * Messaging built: the account locker over the profile's identity and address book, on the backend's locker client,
   * keeping its state in `backend_data_dir`; a write here nudges our other devices.
   */
  void OpenLocker(const OwnerKey&, IdentityStore& identity, ContactsStore& contacts,
                  const std::string& backend_data_dir);
  /** Messaging dropped or Shutdown's (before the identity goes): the locker goes. */
  void CloseLocker(const OwnerKey&);
  /** The account locker: publish this account's state; fetch a seed's. Null until messaging is built. */
  AccountLockerWorkflow* Locker(const OwnerKey&) { return locker_.get(); }
  /** The backend's clients changed: the locker takes the locker client now in force. The owner's thread. */
  void UseLockerClient(const OwnerKey&);
  /**
   * The restored grants into the grant store (Ports::take_grants, blocking), then, after a restore, each contact hears
   * this device's card on the control lane, so its next message opens a session with this device instead of going to
   * the account's earlier device. Both are taken under one lock: a second run finds neither. Worker.
   */
  void ApplyRestoredGrantsThenAnnounce(const OwnerKey&);
  /** Before anything is received: no card older than the newest the locker knew speaks for its account. */
  void ApplyRestoredCardFloors(const OwnerKey&);
  /** The groups a restore brought back, taken (a second call finds none): the owner recreates them. */
  std::vector<AccountStateGroup> TakeRestoredGroups(const OwnerKey&);
  /** After a locker sync: fetch our own photo when another device of the account set a new one (off the UI thread). */
  void RefreshOwnProfileIconSoon(const OwnerKey&);
  /**
   * The master gave out a transfer code valid for `window_ms` from now: a device joining with it is kept (OwnCards;
   * the window runs on the monotonic clock).
   */
  void ExpectDeviceJoin(const OwnerKey&, int64_t window_ms);

private:
  bool Stopping() const { return ports_.stopping && ports_.stopping(); }
  bool Initialized() const { return ports_.initialized && ports_.initialized(); }
  bool MessagingReady() const { return ports_.messaging_ready && ports_.messaging_ready(); }
  /**
   * The identity, which the owner's callers assume open (as the hub's Identity() did). It is there whenever a caller
   * finds the profile open or our own card: the owner opens it before both and lets go of it after our card, in one
   * step of its thread with saying it is closed, and a failed opening says neither. A worker's call has ended by then
   * (a teardown waits for running worker tasks first).
   */
  IdentityStore& Identity() const { return *ports_.identity(); }
  ContactsStore& Contacts() const { return *ports_.contacts(); }
  ProfileSecretsEngine* Secrets() const { return ports_.secrets ? ports_.secrets() : nullptr; }
  OwnCards* Own() const { return ports_.own_cards ? ports_.own_cards() : nullptr; }
  AccountKeyResolver* AccountKeys() const { return ports_.account_keys ? ports_.account_keys() : nullptr; }
  void NudgeSiblings() const {
    if (ports_.nudge_siblings) {
      ports_.nudge_siblings();
    }
  }
  /** The profile's Account ID (empty before the identity reads). Any thread. */
  std::string OwnAccountId() const;
  /** Our newest card as kept among the others (AccountKeyResolver); none before one. */
  std::optional<AccountCard> NewestOwnCard() const;
  /** This account as a locator: Account ID, nickname, this device and the others, the preferred relay. */
  Roe<ContactLocator> OwnLocator() const;
  /** What a restore brought back beyond the account: applied now, or once messaging is up. */
  void QueueRestoredState(AccountStateExtras extras);

  /** Our card as our relays keep it, for a device just linked: kept, its nickname and floor this device's. */
  Roe<void> KeepLinkedAccountCard(const AccountCard& card);
  /** Our preferred relay, for a link reply: none when it is the deployment's (the new device knows that one). */
  std::optional<RelayAddress> LinkRelayHint() const;

  RelayAccess& relays_;
  ProviderRegistrations& registrations_;
  Ports ports_;
  std::mutex own_devices_changed_mu_;
  std::function<void()> on_own_devices_changed_;
  std::function<void()> device_removed_watch_;
  /** The new device's one-time link key while it waits for the reply. */
  LinkOffer link_offer_;
  /** The profile's data directory (Open): our photo's cache. */
  std::string data_dir_;
  /** Our own photo when it was set on another device of the account (after a locker sync); from Open to Close. */
  std::unique_ptr<OwnProfileIconSync> own_icon_sync_;
  /** Our devices' features on our card. */
  OwnDeviceFeatures device_features_;
  /** The account locker on the backend's locker client; from OpenLocker to CloseLocker. */
  std::unique_ptr<AccountLockerWorkflow> locker_;
  static constexpr int64_t kLockerPublishDelayMs = 5 * 1000;
  std::atomic<bool> locker_publish_queued_{false};
  std::mutex account_sync_result_mu_;
  std::function<void(AccountSyncResult)> on_account_sync_result_;
  /** What a restore brought back, until messaging is up to apply it. */
  struct PendingRestore {
    std::vector<AccountStateGroup> groups;
    std::vector<AccountCardFloor> card_floors;
    /** The grants given to the account: taken before the announce below, so its sends carry them. */
    std::vector<AccountStateGrant> grants;
    /** Tell the contacts this device's card (the restored phone is a new device of the account). */
    bool announce = false;
  };
  std::mutex restored_mutex_;
  PendingRestore restored_;
};

} // namespace pp::account
