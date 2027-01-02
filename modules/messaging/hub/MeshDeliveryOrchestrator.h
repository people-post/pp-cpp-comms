#pragma once

#include "messaging/PeerLinkViews.h"
#include "delivery/RelayClients.h"
#include "common/Lifetime.h"
#include "common/Module.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "conversation/types/IThreadStore.h"
#include "pricing/InitiationBillingStore.h"
#include "core/payment/PaymentPromiseStore.h"
#include "messaging/CardAsk.h"
#include "messaging/CardAskGate.h"
#include "messaging/CardShowGate.h"
#include "messaging/CopyAnswerGate.h"
#include "messaging/PeerUpdateMarks.h"
#include "messaging/CopyAsk.h"
#include "messaging/FileAsk.h"
#include "messaging/types/IThreadMentionsStore.h"
#include "messaging/SentCopy.h"
#include "delivery/DeliveryNotice.h"
#include "delivery/DeliveryRowMark.h"
#include "conversation/types/IGroupRosterStore.h"
#include "core/people/PeerKemKeyStore.h"
#include "delivery/types/IPeerSessionStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "delivery/types/SendRelayOptions.h"
#include "messaging/hub/ChatSyncWorkflow.h"
#include "core/net/AccountKeyResolver.h"
#include "core/people/OwnCards.h"
#include "delivery/OutboundMessage.h"
#include "delivery/AccountCardService.h"
#include "core/people/DirectoryShadowCache.h"
#include "conversation/EpochBumpCoordinator.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/InboundThreadIndex.h"
#include "messaging/hub/LateCopies.h"
#include "messaging/hub/OwedCopies.h"
#include "delivery/types/IDirectMessageClient.h"
#include "conversation/PskSessionCoordinator.h"
#include "conversation/PublicPskLockCoordinator.h"
#include "delivery/E2ePublicSessionLogic.h"
#include "delivery/types/SystemControl.h"
#include "delivery/types/IControlLaneSeenStore.h"
#include "delivery/E2ePublicSessionKeys.h"
#include "delivery/hub/DeliveryHost.h"
#include "messaging/hub/RecordsNetwork.h"
#include "messaging/hub/QueuedResend.h"
#include "messaging/RelayReceivePipeline.h"
#include "conversation/GroupInviteGate.h"
#include "core/net/OrgBackendClients.h"
#include "common/Utilities.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <set>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "messaging/types/Names.h"
#include "core/directory/DirectoryWords.h"

namespace pp::conversation {
class GroupMembershipWorkflow;
} // namespace pp::conversation

namespace pp::delivery {
class IChatBlobPeerClient;
class IChatHistoryPeerClient;
} // namespace pp::delivery

namespace pp::messaging {

class AttachmentFetchWorkflow;

class MeshDeliveryOrchestrator : public Module {
public:
  /** Builds the network the records reach peers over, on the orchestrator's stores (none: NoRecordsNetwork). */
  using BuildNetwork = std::function<std::unique_ptr<RecordsNetwork>(RecordsNetwork::Stores)>;

  /**
   * Amp single entry for chat / history / blob: the network `build_network` makes now; its transports attach later
   * (AttachAmpTransports).
   */
  MeshDeliveryOrchestrator(IThreadStore& store, ContactsStore& contacts, IdentityStore& identity,
                           std::shared_ptr<IRelayClient> relay, InboxController& inbox,
                           AccountKeyResolver& account_keys, IPeerSessionStore& psk_store,
                           IGroupRosterStore& group_roster, GroupInviteGate* invite_gate = nullptr,
                           const BuildNetwork& build_network = {});
  /** Waits out a copy's note (CopyAcceptedHook) running on another thread; later ones do nothing. */
  ~MeshDeliveryOrchestrator();

  Roe<ThreadMessage> SendUserMessage(const std::string& thread_id, const std::string& text,
                                     const SendRelayOptions& options = {});
  Roe<ThreadMessage> SendGroupMessage(const std::string& thread_id, const std::string& text,
                                      const SendRelayOptions& options = {});
  /**
   * Re-lock peer initiation billing (`charge_required` system message) then MarkClosed locally.
   * `floor_minor` defaults to local identity initiation_floor when nullopt.
   */
  Roe<void> SendChargeRequired(const std::string& peer_identity, std::optional<int64_t> floor_minor = std::nullopt);
  InitiationBillingStore* InitiationBilling() const { return initiation_billing_; }
  /** Append reaction / reaction_clear annotation on direct or group thread. */
  Roe<ThreadMessage> SendReaction(const std::string& thread_id, const std::string& target_message_id,
                                  const std::string& emoji);
  /** "Delete for everyone": tell the peer / group to delete our message `target_message_id`. */
  Roe<ThreadMessage> SendRetract(const std::string& thread_id, const std::string& target_message_id);
  /**
   * Our edit of our message `target_message_id`: an `edit` annotation with the whole new `text`, as `message_id`, sent
   * at `sent_at_ms` (fixed by the caller). The row stays when the send fails after it was stored (it is marked failed);
   * an error before that stores nothing.
   */
  Roe<ThreadMessage> SendEdit(const std::string& thread_id, const std::string& target_message_id,
                              const std::string& text, const std::string& message_id, int64_t sent_at_ms);
  /** A deleted message that has not gone out yet is not retried. */
  void CancelPendingSend(const std::string& message_id);
  /**
   * When the send of our message `message_id` still under way started (DeliveryOutbox::SendStartedMs) — or, for a row
   * the start will send again (PrimeQueuedResume) and has not yet, this process's start: it shows queued from the first
   * frame, not red until the first sync. Any thread.
   */
  std::optional<int64_t> SendStartedMs(const std::string& message_id) const;
  /**
   * Sends our stored message `message_id` again as itself — the same message id, sealed again for the peer's (or each
   * member's) devices as a first send is — so a recipient that has it already drops the copy (the receive pipeline's
   * dedup by message id, RelayReceivePipeline: BenignDuplicate) and one that does not gets it. Its row is queued again
   * first (a restart before it is through finds it in the outbox). For a message of ours, from this device, carrying a
   * send mark (text, picture / file / voice, card, payment), in a public 1:1 chat or a group (StoredResendAllowed,
   * QueuedResend.h); a private (e2e) chat's numbering is not re-sealed. true: on its way; false: something of it is
   * still under way, nothing done; an error: not sent (not one of those, delivered, or its send failed — then its row
   * is failed again). Blocking (sealing, the store): a worker or the UI thread, as a composer send.
   */
  Roe<bool> ResendStoredMessage(const std::string& thread_id, const std::string& message_id);
  Roe<ThreadMessage> ClearReaction(const std::string& thread_id, const std::string& target_message_id,
                                   const std::string& emoji);
  void PollAndMerge();
  /**
   * Polls our relay inboxes (DeliveryHost::SyncInbox: the preferred one at every sync, the others at every fourth;
   * `force`, a push or a wake, polls every one); the first sync with a relay starts ResumeQueuedSends.
   */
  void SyncInboxFromWake(bool force = true);
  /**
   * After a start: what was still queued when the app last stopped — our rows still pending in the store's
   * outbox — is sent again as itself (ResendStoredMessage), once per process, at the first inbox sync with a relay;
   * one queued longer than kResumeQueuedMaxAgeMs is failed instead (the red mark: a tap sends it). Rows already failed
   * are left as they are (PlanQueuedResume). Blocking: on a worker.
   */
  void ResumeQueuedSends();
  /**
   * At messaging ready, before the first frame reads the marks: which rows the start will send again (PlanQueuedResume,
   * from the store alone) — they show queued until ResumeQueuedSends has them on their way — and those queued too long
   * are failed now. Once per process; ResumeQueuedSends primes itself if nothing did. Blocking (the store).
   */
  void PrimeQueuedResume();
  /**
   * Whether the 1:1 chat `thread_id` is held — the recipient has not added us and its probe is still queued
   * (StrangerHold) — so it sends nothing more for now. Blocking (the store); any thread.
   */
  bool ChatSendHeld(const std::string& thread_id) const;
  /** Tests: sees each sent-copy handed to our other devices. Set before messaging runs. */
  void SetOnMirrorForTest(std::function<void(const ThreadMessage& sent, const SentCopyTarget& target)> seen) {
    on_mirror_for_test_ = std::move(seen);
  }
  /** Tests: how long an ask for a private chat's missing messages holds the next one back. */
  void SetMissingAskWithinForTest(const int64_t within_ms) {
    std::lock_guard lock(missing_asks_mu_);
    missing_ask_within_ms_ = within_ms;
  }
  /** The relay clients. */
  struct RelayClients {
    /** The preferred relay's: clearing the inbox. */
    std::shared_ptr<IRelayClient> preferred;
    /** Where stream history is asked (the relay that holds it); null: `preferred`. */
    std::shared_ptr<IRelayClient> history;
    /** Where the outbox sends: by the recipient's relay list (RelaySendCoordinator); null: `preferred`. */
    IRelayClient* sender = nullptr;
    /** Our inboxes, preferred first (polled). */
    std::vector<RelayInbox> inboxes;
  };
  /** Delivery's (DeliveryHost::SetRelays) and the history the chat sync asks; the open private chat tail-syncs. */
  void SetRelayClients(RelayClients clients);
  /**
   * For the relay sender (RelaySendCoordinator::SetOnCopyAccepted): notes the relay that accepted a copy on the
   * message's row (ThreadMessage::relays) and tells the UI the messages changed. Safe to call after this orchestrator
   * is gone (a node relay's background copy): it then does nothing.
   */
  std::function<void(const RelayEnvelope& envelope, const std::string& relay_key)> CopyAcceptedHook();
  /** Our account card changed here (issued, or a sibling's newer one taken), outside any lock (My relays follow). */
  void SetOnOwnCardChanged(std::function<void(const AccountCard& card)> changed);
  /** The system-control families features bind (call control, …); passed on to the receive path. Not owned. */
  void SetSystemControls(const SystemControlRegistry* controls);
  void SetGroupMembership(GroupMembershipWorkflow* groups);
  void SetInitiationBillingStore(InitiationBillingStore* store);
  void SetProfileDataDir(std::string profile_data_dir);
  /** The profile's content store, for the blob transport (RecordsNetwork::SetContent). */
  void SetContent(std::shared_ptr<CasStore> content);
  /** The control lane's applied ids (the hub's store; null: none kept, every copy applies). */
  void SetControlLaneSeen(IControlLaneSeenStore* seen);
  /**
   * Where the senders' devices that prove themselves are kept (PeerCards::NoteDeviceProvenForCard by the card an
   * envelope names, NoteDeviceProven for one that names none): every checked envelope's, and a Blocked sender's, whose
   * messages are dropped all the same. Not owned, any thread; none: no proof is kept. Set before anything is received.
   */
  void SetDeviceProofs(PeerCards* cards);
  /**
   * What our groups' members missed goes to them once a card of theirs is known (LateCopies). `kept`: where it is
   * written, which must outlive this; null: in memory. Once, before messaging runs; without it nothing goes late.
   */
  void KeepMissedCopies(IGroupMissedStore* kept);
  /** The late copies; null without KeepMissedCopies. */
  LateCopies* Late() { return late_.get(); }
  /**
   * A message of ours goes later to a device of its recipient's that did not get it (OwedCopies). `kept`: where that is
   * written, which must outlive this; null: in memory. Once, before messaging runs; without it nothing goes later.
   */
  void KeepOwedCopies(IOwedCopyStore* kept);
  /** About what `late`'s copies take on a relay; not less. */
  LateTakes LateCopyTakes(const LateCopies::Late& late);
  void SetAttachmentDownloads(AttachmentFetchWorkflow* downloads);
  /** Where a live message that mentions us is marked; null: not marked. */
  void SetThreadMentions(IThreadMentionsStore* mentions) { mentions_ = mentions; }
  /**
   * A group's member check settled (its roster changed): its held mentions are decided — those still under
   * kHeldMentionMaxAgeMs that reach us are marked and alert like a fresh one; the rest are dropped.
   */
  void DecideHeldMentions(const std::string& group_id);
  /**
   * Bind Amp chat/history/blob on an existing orchestrator.
   * Prefer this over destroying/recreating the orchestrator after messaging is ready —
   * in-flight SyncInbox / PostWorker lambdas still hold `this`.
   */
  /** Account cards between devices (the card exchange over Amp). */
  AccountCardService& AccountCards() { return card_service_; }
  /** This account's own key card and device list. */
  OwnCards& OwnAccountCards() { return own_cards_; }
  /**
   * The newest card this device holds per account, for checking group changes: the kept cards, and our own account's.
   */
  GroupCardLookup GroupChangeCards();
  /** Our device list changed (our address goes to our other devices too). */
  void SetOnOwnDevicesChanged(std::function<void()> changed) { on_own_devices_changed_ = std::move(changed); }
  /** A verified notice from another device of our own account arrived (time to sync the locker). */
  /** A group ended by an answer or another device of ours: its chat gets the one unread count, preview and notice. */
  void SurfaceGroupDissolved(const std::string& thread_id);
  /**
   * A participant's event in a chat, worded by it (`text`, in the user's language): the chat's one unread count,
   * preview and notice (a group call that rang here and ended with the user neither answering nor declining).
   */
  void SurfaceParticipantEvent(const std::string& thread_id, const std::string& text);
  void SetOnSiblingNotice(std::function<void()> callback) { on_sibling_notice_ = std::move(callback); }
  /**
   * Our other devices hear that something of the account changed here (the account locker was written): the same
   * `device_list` notice through our own mailbox — receiving any sibling notice prompts a sync.
   */
  void NudgeSiblings();
  /**
   * What we sent shows on our other devices: a sent-copy notice to our own mailbox, when our card lists other devices.
   * Off the caller's thread.
   */
  void MirrorToSiblings(const ThreadMessage& sent, SentCopyTarget target);
  /**
   * Our stored message `message_id` was just delivered (its first copy accepted): our other devices get their copy now
   * — never for a message that is not through, so a sibling never shows as sent what failed. Once per message
   * (ApplyOutcomeToRow::delivered_now).
   */
  void MirrorDelivered(const std::string& thread_id, const std::string& message_id);
  /**
   * A copy may be missing for this device: once kMissingCopyWaitMs passed without the message arriving another way (a
   * copy over a link), ask the sending device for one (`copy_ask`, carrying our card). Once per message.
   */
  void NoteMissingCopy(const RelayReceiveOutcome::MissingCopy& missing);
  /**
   * Another account's device asks for a copy of a message we sent: if this device sent it and the asking device
   * is on the asker's card, seal it one copy in their device pair and send it (direct or group), as often as
   * CopyAnswerGate lets it.
   */
  void AnswerCopyAsk(const CopyAsk& ask, const std::string& asker_account);
  /**
   * The file a file ask is about: the reference of a message of ours (any of our devices sent it) that the asker may
   * read — the 1:1 peer, or a current member of the group — asked from a device on the asker's card. None otherwise.
   */
  std::optional<ContentRef> AskedFileReference(const FileAsk& ask, const std::string& asker_account);
  /** The main device of `account` as its card lists it (the first); none without a card. */
  std::optional<std::string> MainDeviceOf(const std::string& account);
  /**
   * Another account asks for our newer card (`card_ask`): the device named sends it (`device_list`), as often as
   * CardShowGate lets it.
   */
  void AnswerCardAsk(const std::string& to_device, const std::string& asker_account);
  /** Whether we have a tie with an account: a contact, or in a group with us. None: with nobody. Set before messaging runs. */
  void SetTied(std::function<bool(const std::string& account)> tied) { tied_ = std::move(tied); }
  bool Tied(const std::string& account) const { return tied_ && tied_(account); }
  /**
   * The network's transports on the running network (RecordsNetwork::Attach: direct chat, the account cards, chat
   * history, chat blobs); the chat sync and the card exchange take them. False: none attached (no network, or not
   * wired). `worker_post` runs their work off the io lane (none: the app's workers). Setup thread.
   */
  bool AttachAmpTransports(std::function<void(std::function<void()>)> worker_post = {});
  /**
   * Stop serving the ports and let go of the transports before the network goes. They are stopped as they go: empty
   * shells to a call or a job still holding one (PeerTransports).
   */
  void DetachAmpTransports();
  /**
   * Peer-direct attachment blobs (null when mesh unavailable): for a call or a started job to hold, or a holder to keep
   * weakly (PeerTransports' rule 1). Any thread.
   */
  std::shared_ptr<IChatBlobPeerClient> PeerBlobClient() const;
  std::shared_ptr<IChatBlobPeerService> PeerBlobService() const;
  void SetOnMessagesChanged(std::function<void()> callback);
  void NotifyMessagesChanged();
  void SetOnDeliveryNotice(std::function<void(const DeliveryNotice&)> callback);
  /**
   * A sent copy another device of ours made, filed here (as stored): what it means beyond the row is the caller's
   * (a node invite's opening: the invite kept as ours). On the receiving thread; set before the receive runs.
   */
  void SetOnSiblingCopy(std::function<void(const ThreadMessage&)> callback);
  /**
   * Something `account` sent needs a newer app here (a message kept as "update to view", a newer account card):
   * its chat says so. In memory, since this run.
   */
  bool PeerNeedsNewerApp(const std::string& account) const;
  /**
   * Fired on UI thread when a background ingest bumps unread (for OS notify). `mentions_us`: a group message
   * that mentions us (MessageMentionsUs) — it alerts even in a muted group, rate-limited.
   */
  void SetOnBackgroundUnread(
      std::function<void(std::string title, std::string body, std::string thread_id, bool mentions_us)> callback);
  /** Fired on UI thread per inbound message stored in a thread (message id, thread id), as it is synced. */
  void SetOnInboundMessage(std::function<void(std::string message_id, std::string thread_id)> callback);
  /** Where a recent inbound message (by message id) or call (by call id, once its summary arrived) went. */
  std::optional<std::string> ThreadOfInbound(const std::string& id) const { return inbound_threads_.Find(id); }
  /**
   * The keys a directory entry carries for its account: the signing key (kept when it hashes to the
   * Account ID) and the KEM key (kept when the account bound it to itself). Either store refuses the rest.
   */
  void RegisterPeerKeysFromDirectory(const core::DirectoryHit& hit);

  /** Spine B: local tip publisher (device ML-DSA); null when Amp/identity not ready. */

  void MaybeTailSync(const std::string& thread_id);
  /** Full user-initiated sync (async on IO thread). */
  void SyncWithPeer(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_complete = {});
  /** Gap banner retry (async on IO thread). */
  void RetryGapSync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_complete = {});
  /**
   * The gap banner's other choice: the person goes on without the messages a private chat is missing
   * (ThreadTimelineIngest::EndGap). Nothing for a chat in no gap.
   */
  Roe<void> ContinueWithoutMissing(const std::string& thread_id);
  /** Epoch-only bump to recover from compromised state. */
  Roe<uint32_t> StartNewSecureChat(const std::string& thread_id);
  /** Rotate PSK, bump epoch, return OOB bundle JSON. */
  Roe<std::string> RotatePskAndExportBundle(const std::string& thread_id);
  /** Public 1:1 in-band device-lock (not private OOB rotate). */
  Roe<void> LockPublicThreadToThisDevice(const std::string& thread_id);
  Roe<PublicKeyScope> GetPublicKeyScope(const std::string& thread_id) const;
  Roe<bool> CanLockPublicToThisDevice(const std::string& thread_id) const;
  /** PP Support Account id from client-compat; empty disables Support lock gate. */
  void SetSupportAccountId(std::string account_id);
  const std::string& SupportAccountId() const { return support_account_id_; }
  /** Pause ingest/outbound without rotating keys. */
  Roe<void> PauseIntegrityOnly(const std::string& thread_id);

  Roe<PskSessionStatus> GetPskStatus(const std::string& thread_id) const;
  Roe<PskExportView> EnsurePskGenerated(const std::string& thread_id);
  Roe<PskExportView> GetPskExportView(const std::string& thread_id) const;
  Roe<std::string> ExportPskBundleJson(const std::string& thread_id) const;
  Roe<void> ImportPskRawBase64(const std::string& thread_id, const std::string& raw_b64);
  Roe<void> ImportPskBundleJson(const std::string& thread_id, const std::string& bundle_json);
  Roe<void> MarkPskVerified(const std::string& thread_id);
  /** RecordsNetwork::RegisterEndpoint: for a device the peer's kept card lists; with none kept the caller vouches. */
  void RegisterPeerDirectEndpoint(const std::string& peer_account_id, const std::string& multiaddr);
  /** B28: best-first candidate list (RankAmpDialMultiaddrs order) via Amp RegisterEndpoints (RecordsNetwork). */
  void RegisterPeerDirectEndpoints(const std::string& peer_account_id, const std::vector<std::string>& multiaddrs);
  /** Register all multiaddrs from a contact (keyed by its Account ID; IPeerReach::NoteContact). */
  void RegisterContactDirectEndpoints(const Contact& contact);
  /** Fetch one older-history page when scrolled to top. */
  void ScrollBackfill(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_complete = {});
  void TailSyncActiveE2eThread();
  /** The hub's 1 s tick: the warm marks whose spell ran out come off (RecordsNetwork::SecondPassed). */
  void TickMesh();
  /** A direct thread is opened, or about to be used: its peer's key is told (IPeerReach::NoteDirectChat, Opened). */
  void NoteChatOpened(const std::string& thread_id);
  /** The same for a peer's key with no thread (a call's invite or accept): IPeerReach::NoteDirectChat, Opened. */
  void NoteDirectChatOpened(const std::string& peer_key) { Reach().NoteDirectChat(peer_key, DirectChatEvent::Opened); }
  /**
   * Our card to each of `accounts` on the control lane (the `device_list` notice, as to our siblings): a device
   * they do not know yet — one restored from a recovery phrase — is on their list before they next write.
   */
  void NotifyContactsOfDevices(const std::vector<std::string>& accounts);
  /** Snapshotted link UX for the open thread (header + soft banner). */
  ThreadPeerLinkView GetThreadPeerLink(const std::string& thread_id) const;
  /** The link view's retry: reach the thread's peer now, past a failed reach's wait (DirectChatEvent::RetryAsked). */
  void NoteRetryAsked(const std::string& thread_id);

  /**
   * The network the records reach peers over: its transports, who a key names, the dial book, the warm marks. Owned
   * here (its transports reach this orchestrator), from construction to its end.
   */
  RecordsNetwork& Network() { return *network_; }

  // --- Delivery's (DeliveryHost): forwards until the callers reach it -----------------------------------------
  /** The outbox, the control lane, relay grants, recipients' relays and our relay inboxes this orchestrator rides. */
  DeliveryHost& Delivery() { return delivery_; }
  /** DeliveryHost::HoldInboxSync. Any thread. */
  void HoldInboxSync(bool held) { delivery_.HoldInboxSync(held); }
  using RelayPollState = DeliveryHost::RelayPollState;
  RelayPollState RelayPoll() const { return delivery_.RelayPoll(); }
  void ResetRelayPoll() { delivery_.ResetRelayPoll(); }
  void SetOnRelayPollChanged(std::function<void(RelayPollState)> callback) {
    delivery_.SetOnRelayPollChanged(std::move(callback));
  }
  void SetOnRelayNotRegistered(std::function<void()> callback) {
    delivery_.SetOnRelayNotRegistered(std::move(callback));
  }
  Roe<RelayDeleteResult> ClearUndeliveredOlderThan(int older_than_days) {
    return delivery_.ClearUndeliveredOlderThan(older_than_days);
  }
  void RetryFailedOutbound() { delivery_.RetryFailedOutbound(); }
  void SetInboxReady(std::function<bool(const std::string& origin)> ready) {
    delivery_.SetInboxReady(std::move(ready));
  }
  void SetInboxMailbox(std::function<std::string(const std::string& origin, bool preferred)> mailbox) {
    delivery_.SetInboxMailbox(std::move(mailbox));
  }
  void SetOnInboxPolled(std::function<void(const std::string& origin, bool ok)> polled) {
    delivery_.SetOnInboxPolled(std::move(polled));
  }
  void SetCardDirectories(std::vector<std::string> origins) { delivery_.SetCardDirectories(std::move(origins)); }
  /** With the fetch of a card for later sends on a worker (RelayRoutes::refresh_later). */
  RelayRoutes RecipientRelayRoutes();
  static std::optional<std::string> RelayRecipientFor(const std::string& account_id) {
    return DeliveryHost::RelayRecipientFor(account_id);
  }
  RelayGrantCoordinator& RelayGrants() { return delivery_.RelayGrants(); }
  void SetRelayGrantStore(IRelayGrantStore* store) { delivery_.SetRelayGrantStore(store); }
  /** Relay grants for the peers of a participant's live session (delivery's GrantSessionPeers). */
  void GrantSessionPeers(std::vector<std::string> accounts) { delivery_.GrantSessionPeers(std::move(accounts)); }
  void OnGrantReceived(const std::string& grantor) { delivery_.OnGrantReceived(grantor); }
  Roe<void> SendControl(const std::string& peer_identity, const ThreadMessage& control, bool urgent = false,
                        bool with_card = false) {
    return delivery_.SendControl(peer_identity, control, urgent, with_card);
  }
  void SendControlToMany(std::vector<ControlSend> sends, ControlSendsDone done = {},
                         WorkerLane lane = WorkerLane::Critical) {
    delivery_.SendControlToMany(std::move(sends), std::move(done), lane);
  }
  Roe<void> NotifyOwnDevices(const ThreadMessage& control) { return delivery_.NotifyOwnDevices(control); }

  /** `job` on a worker, that much later; never once this has gone. */
  void PostLater(int64_t delay_ms, std::function<void()> job);

private:
  /** The constructor's steps: card hooks (our card's changes). */
  void WireCardHooks();
  /** The receive pipeline and what its cards, edits and retractions reach. */
  void WireReceivePipeline(GroupInviteGate* invite_gate);
  /**
   * Delivery's ports (DeliveryHost::Ports: the transports, the card exchange, a locator's relay, a batch taken in, a
   * send's outcome on its row, the paused threads), and the transports' inbound and device lookups.
   */
  void WireOutbox();
  /** A message to or from a peer over its link (IPeerReach::NoteDirectChat, Exchanged): the device and the chat's peer. */
  void NoteMessageActivity(const std::string& thread_id, const std::string& device_peer_id);
  TrustLevel ResolveThreadTrust(const Thread& thread) const;
  /** Reaching peers directly, as records ask it. */
  IPeerReach& Reach() { return network_->Reach(); }
  const IPeerReach& Reach() const { return network_->Reach(); }
  /** The direct-chat transport is attached and reaches `peer_key` now. */
  bool AmpReaches(const std::string& peer_key) const { return Reach().Reaches(peer_key); }
  /** The peer's account KEM public key (directory). */
  Roe<ByteVector> PeerKemPublicKey(const PeerSessionKey& key) const;
  void NotifyDeliveryIssue(const Thread& thread, const std::string& message_id, SendFailure failure,
                           const std::string& detail);
  void MaybeSurfaceReceiveFailure(const RelayReceiveOutcome& outcome);
  /**
   * `account` sent what only a newer app reads (ReceiveFailure::NeedsUpdate): it is marked, and the user is told once
   * per kNeedsUpdateNoticeGapMs (a toast naming the sender; for our own account, "another device").
   */
  void NotePeerNeedsUpdate(const std::string& account, const std::string& detail);
  void MaybeEnqueueAttachmentDownload(const RelayReceiveOutcome& outcome);
  /** A filed sent copy of ours: its attachment fetched, and SetOnSiblingCopy told. */
  void NoteSiblingCopy(const RelayReceiveOutcome& outcome);
  /**
   * A 1:1 message's request (or one of its copies) ended: its row as ApplyOutcomeToRow marks it (failed only when
   * nothing of it is still being tried), and the reason told when it failed now.
   */
  void ApplySendOutcome(const DeliveryOutcome& outcome);
  /** ApplyOutcomeToRow, one outcome at a time. */
  RowMarkResult MarkRow(const DeliveryOutcome& outcome, bool still_under_way);
  /** A send of ours in a 1:1 chat refused for the stranger quota and queued: the chat is held, one line says so. */
  void NoteStrangerHeld(const std::string& thread_id, const std::string& message_id);
  /**
   * The send of the stored 1:1 row `appended` (`wire`: what goes on the wire) in `thread`: a copy for each of the
   * peer's devices, or the account copy, handed to the outbox. An error when nothing could be handed over (the caller
   * fails the row).
   */
  Roe<void> DispatchDirect(const Thread& thread, const ThreadMessage& appended, const ThreadMessage& wire,
                           const SendRelayOptions& options);
  /** The send of the stored group row `message` to each other member's devices (`members`), as DispatchDirect. */
  Roe<void> DispatchGroup(const Thread& thread, const ThreadMessage& message, const std::string& text,
                          const SendRelayOptions& options, const std::vector<GroupRosterMember>& members,
                          const LocalIdentity& identity);
  /** DispatchGroup, saying how many sends it handed to the outbox. `card_shown`: EnvelopeSender's. */
  Roe<size_t> SendGroupCopies(const Thread& thread, const ThreadMessage& message, const std::string& text,
                              const SendRelayOptions& options, const std::vector<GroupRosterMember>& members,
                              const LocalIdentity& identity, bool card_shown = false);
  /** LateCopies' send: the message as it is now, waking nobody. */
  Roe<size_t> SendLateCopy(const LateCopies::Late& late);
  /**
   * What a direct chat's send does before its copies are sealed, a first send's and one sent again as itself
   * (ResendStoredMessage) alike: the initiation billing gate (skipped for `system_control`) and a 1:1 pair restored
   * without our numbering starting its next epoch (StartNextEpochIfRestored). An error: nothing is sent.
   */
  Roe<void> PrepareDirectDispatch(const Thread& thread, bool system_control);
  /**
   * The rows of `thread_id` the start sends again (awaiting_resume_), handed to the outbox now, in order — before a new
   * send of that chat, so it waits behind them as behind any earlier message. Blocking: as ResendStoredMessage.
   */
  void ResumeAwaitingIn(const std::string& thread_id);
  /** A pair whose session came back without this device's numbering starts its next epoch. */
  Roe<void> StartNextEpochIfRestored(const Thread& thread);
  /** A pair this device lost its numbering in starts its next epoch: 1:1 sends and group copies. */
  Roe<void> StartNextPairEpochIfRestored(const PeerSessionKey& key);
  /**
   * One member's copy of a group message ended: that member's reachability, the row once any copy is out, and failed
   * once the last copy ends with none out.
   */
  void ApplyGroupMemberOutcome(const DeliveryOutcome& outcome);
  /** A card of the account is kept (no lookup). */
  bool CardKept(const std::string& account_id);
  void MarkGroupMemberMissed(const std::string& group_id, const std::string& member);
  void NotifyGroupMembersMissed(const std::string& thread_id, const std::string& message_id);
  void MaybeRepairGap(const std::string& thread_id, const RelayEnvelope& envelope);
  /**
   * Asks for all that a private chat misses, one ask of it at a time: a gap opened meanwhile is asked for once more
   * when that ask has ended, however many opened. An ask that has not ended in `missing_ask_within_ms_` holds none
   * back: the next gap to open is asked for beside it.
   */
  void AskForMissing(const std::string& thread_id);
  void RunMissingAsk(const std::string& thread_id);
  void RunSyncOnIo(const std::string& thread_id, std::function<void(std::function<void(Roe<ChatSyncResult>)>)> task,
                   std::function<void(Roe<ChatSyncResult>)> on_complete);
  bool IsE2ePrivateThread(const std::string& thread_id) const;
  bool IsThreadCompromised(const std::string& thread_id) const;
  bool IsPskReadyToSend(const std::string& thread_id) const;
  /** A family's live exchange (a call): no key rotation, no background history sync meanwhile. */
  std::optional<std::string> LiveExchange() const;
  Roe<void> MaybeSendPublicAutoRekey(const std::string& thread_id);
  Roe<ThreadMessage> SendPublicPskRotate(const std::string& thread_id, PublicPskRotateKind kind);
  void PurgeRetryQueueForThread(const std::string& thread_id);
  void HandleDirectInbound(RelayEnvelope envelope, const std::string& from_peer_id);
  /**
   * The relay refused a stranger's send to `recipient` for its price: the chat shows it, over our kept card until a
   * newer one; a card that says another price, or none, is fetched again (RecipientRelays::Refresh).
   */
  void NotePaymentRequired(const std::string& recipient, int64_t floor);
  /** The contact of `account_id`, when there is one, to the network again: a device of it is newly proven. UI. */
  void NoteContactOf(const std::string& account_id);
  /** After an inbound envelope: a verified sender is online (its grants). */
  void NoteVerifiedSender(const RelayEnvelope& envelope, bool sender_verified);

  static constexpr int64_t kReceiveFailureNoticeCooldownMs = 5 * 60 * 1000;

  IThreadStore& store_;
  ContactsStore& contacts_;
  IdentityStore& identity_;
  mutable std::mutex own_hooks_mu_;
  std::function<void(const AccountCard&)> on_own_card_changed_;
  InboxController& inbox_;
  AccountKeyResolver& account_keys_;
  IPeerSessionStore& psk_store_;
  IGroupRosterStore& group_roster_;
  GroupMembershipWorkflow* groups_ = nullptr;
  InitiationBillingStore* initiation_billing_ = nullptr;
  AttachmentFetchWorkflow* attachment_downloads_ = nullptr;
  std::string profile_data_dir_;
  /** Control-lane ids applied (profile.db); declared before the pipeline that reads it. */
  IControlLaneSeenStore* control_lane_seen_ = nullptr;
  std::unique_ptr<RelayReceivePipeline> receive_pipeline_;
  /**
   * The network: the peer links, direct chat and the account cards over them, chat history and chat blobs, the peers'
   * dial endpoints, the warm marks. After the pipeline its inbound port feeds, so it goes first.
   */
  std::unique_ptr<RecordsNetwork> network_;
  std::unique_ptr<ChatSyncWorkflow> chat_sync_;
  EpochBumpCoordinator epoch_coordinator_;
  PskSessionCoordinator psk_coordinator_;
  PublicPskLockCoordinator public_lock_;
  const SystemControlRegistry* controls_ = nullptr;
  std::string support_account_id_;
  std::function<void()> on_messages_changed_;
  std::function<void(const DeliveryNotice&)> on_delivery_notice_;
  std::function<void(const ThreadMessage&)> on_sibling_copy_;
  std::function<void(std::string, std::string, std::string, bool)> on_background_unread_;
  std::function<void(std::string, std::string)> on_inbound_message_;
  InboundThreadIndex inbound_threads_;
  /**
   * Remembers where a stored inbound message went (and the call, when it is a call summary); returns the ids
   * to announce through `on_inbound_message_`. Independent of whether that callback is set yet.
   */
  std::vector<std::string> NoteInbound(const std::string& message_id, const RelayReceiveOutcome& outcome);
  /** Whether a stored inbound message in `thread_id` mentions us. */
  /** A persisted message's notice for a user who is away (not attentive — the open chat too); none otherwise. */
  struct BackgroundNotice {
    std::string title;
    std::string body;
    std::string thread_id;
    bool mentions_us = false;
  };
  /** What the ingest of one relay batch leaves for the UI. */
  struct RelayIngestNotes {
    bool changed = false;
    std::vector<BackgroundNotice> background_notices;
    std::vector<std::pair<std::string, std::string>> inbound_messages;
  };
  /** A poll's batch from our relays (DeliveryHost::Ports::take), through the receive pipeline (the critical worker). */
  void TakeRelayBatch(const RelayInboxCoordinator::Batch& batch, const std::string& local_account_id);
  void IngestRelayEnvelope(const RelayEnvelope& envelope, const std::string& local_account_id, RelayIngestNotes& notes);
  /** The relay inbox a message was read from, noted on its row (a new one or one stored before); true when noted. */
  bool NoteReadFromRelay(const RelayEnvelope& envelope, const RelayReceiveOutcome& outcome);
  void NoteCopyAccepted(const RelayEnvelope& envelope, const std::string& relay_key);
  /**
   * A message of a chat cleared or deleted here, come again (IThreadTranscript::WasMessageRemoved: a mailbox read
   * from its start, a copy sent again): dropped before the receive pipeline — no chat made, no unread, no notice.
   */
  bool RemovedHere(const RelayEnvelope& envelope, const std::string& local_account_id) const;
  void PostRelayIngestNotes(RelayIngestNotes notes);
  std::optional<BackgroundNotice> BackgroundNoticeFor(const RelayReceiveOutcome& outcome,
                                                      const std::string& local_account);
  /**
   * A group event about this account (removed; its accept met a full group) arrived in a direct message that stays
   * quiet: the GROUP thread counts it unread, and the user away gets a notice for it.
   */
  std::optional<BackgroundNotice> NoteEventAboutUs(const RelayReceiveOutcome& outcome);
  /** Shows a notice, on the UI thread; bound to this object's life where it is made. */
  std::function<void(const BackgroundNotice&)> BoundNotice();
  /** The group's changes that queued in a burst, taken in that much later and followed up as on arrival. */
  void TakeInQueuedLater(const std::string& group_id, int64_t delay_ms);
  /**
   * A group dissolved. Its chat gets the one unread count / preview, and the notice for a user who is away;
   * the DM that carried the news gets none. None when the outcome dissolved no group.
   */
  std::optional<BackgroundNotice> NoticeGroupDissolved(const RelayReceiveOutcome& outcome);
  std::optional<BackgroundNotice> NoticeGroupDissolvedIn(const std::string& thread_id);
  /** The unread count and the away user's notice for a local event whose preview is `text`. */
  std::optional<BackgroundNotice> NoticeLocalEvent(const std::string& thread_id, const std::string& text);
  /** A live message that mentions us is marked (unless its chat is open); one that cannot be decided is held. */
  void NoteMention(const RelayReceiveOutcome& outcome, const std::string& local_account);
  struct HeldMention {
    std::string group_id;
    std::string thread_id;
    ThreadMessage message;
    std::string local_account;
    int64_t held_at_ms = 0; // util::MonotonicNowMs
  };
  IThreadMentionsStore* mentions_ = nullptr;
  /** How long a suspected missing copy waits for the message to come another way before it is asked for. */
  static constexpr int64_t kMissingCopyWaitMs = 20 * 1000;
  std::mutex asked_copies_mutex_;
  std::set<std::string> asked_copies_; // message ids asked for (bounded)
  /**
   * An envelope said its sender's list is newer than ours, or could not be checked for want of a card — ask that device
   * for it, through the relay, when card_ask_gate_ allows (an unverified envelope's word is rate-limited).
   */
  void AskForNewerCard(const std::string& account, const std::string& device, int64_t issued_at,
                       CardAskGate::Source source);
  std::mutex card_asks_mutex_;
  CardAskGate card_ask_gate_; // under card_asks_mutex_
  /**
   * A verified lane message from `account` this device could not read (no copy for it, or an account copy that did not
   * open) — tell it our card (`device_list`), so its next message has a copy for this device, as often as CardShowGate
   * lets it. The message itself is not asked for: signaling is stale by then.
   */
  void ShowCardTo(const std::string& account);
  /**
   * A card of `account`'s may be kept now (a verified envelope of its, a roster's card): the lane messages of its held
   * for one (RelayReceivePipeline::ReplayHeldControl) are checked again on a worker, and followed up as on arrival.
   */
  void ReplayHeldControl(const std::string& account);
  /**
   * Counts one card to `account`, in card_show_gate_ and with a mark that outlives this run (CardShownMark); false: not
   * now. Reads the address book and the rosters.
   */
  bool MaySendCardTo(const std::string& account);
  CardShowGate card_show_gate_; // under card_asks_mutex_
  /** Counts one copy of `message_id` to `device` of `account`, in copy_answer_gate_ and with a mark; false: not now. */
  bool MaySendCopyTo(const std::string& account, const std::string& device, const std::string& message_id);
  CopyAnswerGate copy_answer_gate_; // under asked_copies_mutex_
  std::function<bool(const std::string& account)> tied_;
  /** A message of ours someone asked about, its thread, and the asking device as the asker's card lists it. */
  struct AskedMessage {
    Thread thread;
    ThreadMessage message;
    AccountCardDevice device;
  };
  /** The checks every ask about a message of ours goes through (copy_ask, file_ask). */
  std::optional<AskedMessage> FindAskedMessage(const std::string& message_id, const std::string& group_id,
                                               const std::string& from_device, const std::string& asker_account);
  /** Why one device's copy is sealed again: it asked for it, or it is owed it (OwedCopies: one attempt, that way). */
  enum class CopyFor {
    Asked,
    OwedByLink,
    OwedByRelay,
  };
  Roe<void> ResendDirectCopy(const Thread& thread, const ThreadMessage& message, const std::string& asker,
                             const AccountCardDevice& device, CopyFor why = CopyFor::Asked);
  Roe<void> ResendGroupCopy(const Thread& thread, const ThreadMessage& message, const std::string& asker,
                            const AccountCardDevice& device, CopyFor why = CopyFor::Asked);
  /** The one copy's record, handed to the outbox. */
  void SendResentCopy(const Thread& thread, const ThreadMessage& message, const std::string& account,
                      const std::string& device, RelayEnvelope envelope, CopyFor why);
  /** Whether a message to `account_id` in `thread`, sent now, would go (OwedCopies::Ports::may_send). */
  OwedCopies::May MaySendNow(const Thread& thread, const std::string& account_id);
  /** The recipient's account an outcome of `thread`'s is for. */
  static std::string RecipientOf(const DeliveryOutcome& outcome, const Thread& thread);
  /** Before the row hears of it: true when it was an owed copy's, which the row is not told. */
  bool TakeOwedOutcome(const DeliveryOutcome& outcome);
  /** After the row: the devices it did not reach are owed it, and a relay that took it may take what is owed. */
  void NoteReach(const DeliveryOutcome& outcome);
  std::mutex held_mentions_mutex_;
  std::vector<HeldMention> held_mentions_;
  bool InboundMentionsUs(const std::string& thread_id, const ThreadMessage& message, const std::string& local_account);
  mutable std::mutex receive_failure_mutex_;
  std::unordered_map<std::string, int64_t> receive_failure_last_ms_; // util::MonotonicNowMs
  PeerUpdateMarks peer_update_marks_;                                // under receive_failure_mutex_
  /** Our key card for an envelope carrying a key_init (none when the identity is not ready). */
  /** Our account card as envelopes carry it (with a key_init); none when it cannot be issued. */
  std::optional<Object> OwnCardJson();
  /** Who we are on the envelopes we send (this device signs them). */
  Roe<EnvelopeSender> OwnSender(const LocalIdentity& identity);
  /** The peer's devices on its newest kept card; empty while we know none (an account copy then). */
  std::vector<AccountCardDevice> PeerDevices(const std::string& account_id);
  /** This device's signature on an envelope. */
  Roe<void> SignEnvelope(RelayEnvelope& envelope);
  /** Our card to our other devices, through our own mailbox. */
  void NotifySiblings();
  /** The issue time of the own card our siblings were last told (a mesh bring-up does not repeat it). */
  std::atomic<int64_t> siblings_told_card_at_{0};
  /** A link to device `peer_id` is up (its copy goes over it). */
  bool LinkedTo(const std::string& peer_id) const { return Reach().Linked(peer_id); }
  /** The pair's e2e_public sessions (the control lane, call media-key wraps); delivery_'s lane seals in them. */
  E2ePublicSessionKeys session_keys_;
  /** Our cards: the key card carried with every key_init, the account card served to who asks. */
  OwnCards own_cards_;
  std::function<void()> on_sibling_notice_;
  std::function<void()> on_own_devices_changed_;
  AccountCardService card_service_;
  /**
   * When this orchestrator was made: a row written since (its stored time, so the wall clock) is sent by its own send,
   * never by ResumeQueuedSends. `created_mono_ms_`: the same moment on the monotonic clock, the start SendStartedMs
   * gives a row waiting for that resume (the outbox's start times are monotonic).
   */
  const int64_t created_ms_ = util::NowUnixMs();
  const int64_t created_mono_ms_ = util::MonotonicNowMs();
  /** Tests: each sent-copy handed to our siblings (MirrorToSiblings), before the device check. */
  std::function<void(const ThreadMessage& sent, const SentCopyTarget& target)> on_mirror_for_test_;
  /** ResumeQueuedSends ran (or is running) in this process: the first inbox sync with a relay starts it. */
  std::atomic<bool> queued_sends_resumed_{false};
  /** PrimeQueuedResume's plan: the rows to send again, not yet handed to the outbox (shown queued meanwhile). */
  mutable std::mutex resume_mu_;
  bool resume_primed_ = false;
  std::vector<QueuedRow> awaiting_resume_;
  /** One "held" line per chat (NoteStrangerHeld): outcomes on several workers never both add one. */
  std::mutex stranger_hold_mu_;
  std::mutex missing_asks_mu_;
  /** An ask for a private chat's missing messages: when it began, and whether another gap opened since. */
  struct MissingAsk {
    int64_t began_ms = 0; // util::MonotonicNowMs
    bool again = false;
  };
  std::map<std::string, MissingAsk> missing_asks_; // by thread
  /** Longer than one page may take of the peer and then of the relay. */
  int64_t missing_ask_within_ms_ = 2 * 60 * 1000;
  /** One row mark at a time (MarkRow): a message's copies that end together never both find it not yet failed. */
  std::mutex row_mark_mu_;
  /** One ResendStoredMessage at a time: a tap and the start's resume never both send a message. */
  std::mutex stored_resend_mu_;
  /** One relay batch through the pipeline at a time (two relays may carry the same message). */
  std::mutex relay_ingest_mu_;
  std::atomic<bool> sync_pending_{false};
  /** Hands its sends to delivery_ and hears how they ended: outlives it, and is stopped before it goes. */
  std::unique_ptr<LateCopies> late_;
  std::unique_ptr<OwedCopies> owed_;
  /** What CopyAcceptedHook bound: a node relay's copy may be accepted on the background after this is gone. */
  pp::Lifetime copies_lifetime_;
  /**
   * Delivery: the outbox, the control lane, relay grants, recipients' relays and our relay inboxes.
   * Last: its inbox polls and its sends' outcomes reach the members above through its ports, so it goes first (its
   * inboxes first of all, as before), and its lane seals in session_keys_ with own_cards_, which outlive it.
   */
  DeliveryHost delivery_;
};

} // namespace pp::messaging
