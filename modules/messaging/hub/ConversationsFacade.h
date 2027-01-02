#pragma once

#include "messaging/hub/QueuedResend.h"

#include "core/crypto/CryptoTypes.h"
#include "delivery/TextSpans.h"
#include "conversation/types/GroupTypes.h"
#include "conversation/hub/GroupInviteLinkWorkflow.h"
#include "delivery/hub/NodeRelayPayments.h"
#include "delivery/hub/NodeRelaysWorkflow.h"
#include "delivery/OurNodeRelays.h"
#include "conversation/types/IThreadStore.h"
#include "delivery/types/SendRelayOptions.h"
#include "messaging/types/IThreadLocalPrefsStore.h"
#include "messaging/types/IThreadMentionsStore.h"
#include "delivery/types/SyncStateTypes.h"
#include "conversation/types/ThreadTypes.h"
#include "core/net/OrgBackendClients.h"
#include "core/net/RegistrationClient.h"
#include "core/people/ContactTypes.h"
#include "core/people/types/IdentityTypes.h"
#include "core/people/ProfileIdentityView.h"
#include "common/Error.h"
#include "messaging/types/ActionNotice.h"
#include "account/hub/ContactCardExchange.h"
#include "messaging/types/ContactShareResult.h"
#include "conversation/hub/GroupInviteBatch.h"
#include "messaging/hub/AgentInboundPorts.h"
#include "messaging/hub/ChatFiles.h"
#include "messaging/hub/ChatSyncWorkflow.h"
#include "messaging/hub/MessageRouter.h"
#include "messaging/hub/MessagingUiPorts.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "conversation/PskSessionCoordinator.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "messaging/types/Names.h"
#include "core/directory/DirectoryWords.h"

namespace pp::messaging {

class ConversationsHub;

/**
 * The chats, for an app's pages and tools: threads, sends, groups, the router. A non-owning wrapper around the hub, so
 * that no page depends on ConversationsHub. What another part answers is not here; a page calls that part: our relays
 * and node relays (delivery's RelayAccess, NodeRelayAccess), our account, registrations and people (account's
 * OwnAccount, ProviderRegistrations, KnownPeople), the chats' files (ChatFiles), paying a relay's owner (RelayOwnerPay).
 */
class ConversationsFacade {
public:
  explicit ConversationsFacade(ConversationsHub& hub);

  // --- Core / lifecycle -----------------------------------------------------
  MessagingView Snapshot();
  bool HasRouter();
  bool IsInitialized();
  bool IsMessagingReady();
  bool IsMeshReady();
  /** The OS reports no usable network right now (airplane mode, no route); false while unknown. */
  bool DeviceOffline();
  IThreadStore* ThreadStore();
  void BindAgentInbound(AgentInboundPorts ports);
  void SuspendMeshColdPeers();

  // --- Inbox ----------------------------------------------------------------
  const std::string& ActiveThreadId();
  Roe<Thread> GetActiveThread();
  /** One more unread in `thread_id` (an AI answer that arrived while its page was not shown). */
  void IncrementUnread(const std::string& thread_id);
  Roe<std::vector<Thread>> ListThreads();
  void KeepThreadListed(const std::string& thread_id);
  /** True when this device's live session is for this thread (a participant's: a call's origin, peer or group). */
  bool ThreadHasLiveSession(const std::string& thread_id);
  /** The session's participants answer ThreadHasLiveSession (feature-level wiring sets it; none: never). */
  void SetLiveSessionQuery(std::function<bool(const Thread& thread)> query);
  /**
   * A live session is starting here or this device is in one (a call ringing or in progress; any thread). False when
   * no participant is wired.
   */
  bool AnySessionLive();
  void SetAnySessionLiveQuery(std::function<bool()> query);
  Roe<Thread> OpenThread(const std::string& thread_id);
  Roe<void> CloseThread(const std::string& thread_id);
  void ClearActiveThread();
  Roe<Thread> CreateNewAiThread();
  /** A new AI thread, stored but not opened (the ask-AI panel's conversation when there is none yet). */
  Roe<Thread> CreateAiThread();
  Roe<void> UpdatePreview(const std::string& thread_id, const std::string& preview, bool assistant_text = false);
  Roe<void> ClearThreadHistory(const std::string& thread_id, bool forget_memory);
  Roe<void> DeleteMessageForMe(const std::string& thread_id, const std::string& message_id);
  Roe<std::optional<ThreadMessage>> GetMessage(const std::string& thread_id, const std::string& message_id);
  /** The rows of `thread_id` whose `generation` is one of `generations`, oldest first (IThreadTranscript). */
  Roe<std::vector<ThreadMessage>> GetMessagesByGeneration(const std::string& thread_id,
                                                          const std::vector<std::string>& generations);
  /** Our own message, for everyone in the chat / group. Blocking (network): call off the UI thread. */
  Roe<void> DeleteMessageForEveryone(const std::string& thread_id, const std::string& message_id);
  /** Edit our message (ConversationsHub::EditMessage); `tapped_at_ms`: when Send was tapped. */
  Roe<ThreadMessage> EditMessage(const std::string& thread_id, const std::string& message_id,
                                 const std::string& new_text, int64_t tapped_at_ms);
  /** Send again the edit of our message that did not go out (ConversationsHub::ResendEdit). */
  Roe<ThreadMessage> ResendEdit(const std::string& thread_id, const std::string& message_id);
  /**
   * Whether the 1:1 chat `thread_id` is held — the recipient has not added us and a refused message of ours is still
   * queued — so nothing more is sent for now (MeshDeliveryOrchestrator::ChatSendHeld). Blocking (the store).
   */
  bool ChatSendHeld(const std::string& thread_id);
  /** Send our failed message again as itself, after a tap on its red mark (ConversationsHub::ResendMessageAsync). */
  void ResendMessageAsync(const std::string& thread_id, const std::string& message_id,
                          std::function<void(Roe<StoredResendAnswer>)> on_done);
  void MarkThreadRead(const std::string& thread_id);
  /** Per-thread local settings (pin / mute / archive); rows that differ from the defaults. */
  Roe<std::vector<ThreadLocalPrefs>> ListThreadLocalPrefs();
  Roe<ThreadLocalPrefs> GetThreadLocalPrefs(const std::string& thread_id);
  Roe<void> SetThreadLocalPrefs(const ThreadLocalPrefs& prefs);
  Roe<void> ForgetThreadMemory(const std::string& thread_id);
  Roe<void> SetThreadLocalTitle(const std::string& thread_id, const std::string& local_title);
  /** Names an AI thread after its first question; a no-op once it has any other title. No thread-changed notify. */
  Roe<void> NameAiThreadFromFirstMessage(const std::string& thread_id, const std::string& first_message);
  Roe<Thread> FindOrCreateDirectThread(const std::string& contact_id, ThreadChannel channel);
  void NotifyThreadChanged();
  /** Runs on the UI thread while the runtime runs, posted from whichever thread changed the list (a receive path's
   *  too): it never waits for the session's thread (SetOnMessagesChanged). Unwiring (nullptr) does not stop a call
   *  already posted: clear it behind the runtime's teardown gate (InboxController::SetOnThreadChanged). */
  void SetOnThreadChanged(std::function<void()> callback);
  /** The rows of this chat moved: a `display_order` read before is read again (InboxController::SetOnChatOrderMoved). */
  void SetOnChatOrderMoved(std::function<void(const std::string& thread_id)> callback);
  PeerDisplayLabel ResolveThreadLabel(const Thread& thread);
  /** The name a message's sender (a contact id, or a group member's account id) shows; `trust` says how sure it is. */
  PeerDisplayLabel ResolveSenderLabel(const std::string& sender_contact_id);
  /** The thread's transcript (a window of it); the GUI draws it with TranscriptFactsFor(). */
  std::vector<TranscriptRow> BuildTranscript(const std::string& thread_id, std::optional<int64_t> oldest_inclusive,
                                             std::optional<int64_t> newest_inclusive = std::nullopt);
  TranscriptFacts TranscriptFactsFor();
  /** Active profile data directory (stores, session plaintext views). */
  const std::string& ProfileDataDir() const;
  bool HasLocalMessagesBefore(const std::string& thread_id, int64_t before_display_order);
  int SumUnread();
  /** SumUnread(), or empty when the chats could not be listed (the app icon is then left alone). */
  std::optional<int> SumUnreadIfKnown();

  // --- Store ----------------------------------------------------------------
  Roe<std::optional<Thread>> GetThread(const std::string& thread_id);
  Roe<std::vector<ThreadMessage>> GetMessagesPage(const std::string& thread_id, std::optional<int64_t> before,
                                                  int limit);
  /** Every message of the thread, oldest first (search inside a chat). Reads and decrypts it all: off the UI thread. */
  Roe<std::vector<ThreadMessage>> GetMessages(const std::string& thread_id);
  Roe<ThreadMessage> AppendMessage(const ThreadMessage& message);
  Roe<bool> UpdateMessage(const ThreadMessage& message);
  Roe<uint32_t> GetChatTargetSessionEpoch(const std::string& thread_id);
  Roe<PeerSyncState> GetPeerSyncState(const std::string& thread_id, uint32_t epoch);

  // --- P2P ------------------------------------------------------------------
  void MaybeTailSync(const std::string& thread_id);
  Roe<ThreadMessage> SendUserMessage(const std::string& thread_id, const std::string& text, SendRelayOptions opts);
  Roe<ThreadMessage> SendGroupMessage(const std::string& thread_id, const std::string& text, SendRelayOptions opts);
  /**
   * A group text with marked ranges (mentions, `@everyone`): spans checked (structure, ranges; a bad range is dropped,
   * the text stays) and sent in the ChatPayload (type 6); the row keeps them in `payload_json`.
   */
  Roe<ThreadMessage> SendGroupText(const std::string& thread_id, const std::string& text, std::vector<TextSpan> spans);
  /** The chats with an unread message that mentions us; empty when unknown. */
  std::set<std::string> ThreadsWithMentions();
  /** Those chats with how many unread mentions each has; empty when unknown. */
  std::map<std::string, int> MentionCounts();
  /** The oldest unread mention in a chat — where opening it can jump to; none when it has none. */
  std::optional<std::string> OldestMention(const std::string& thread_id);
  /** The newest mention over every chat, read or not (Home's Mentions widget); none when none or unknown. */
  std::optional<IThreadMentionsStore::Mention> LatestMention();
  /** Share contact `contact_id` into a chat as a contact card: its account's card, its name. */
  Roe<ThreadMessage> ShareContact(const std::string& thread_id, const std::string& contact_id);
  /** The same, saying where it stopped (see ContactShareResult). */
  ContactShareResult ShareContactStaged(const std::string& thread_id, const std::string& contact_id);
  /** *Add* on a contact card in a chat: checks the card, keeps the account's keys, adds (or finds) the contact. */
  Roe<Contact> AddContactFromCard(const std::string& thread_id, const std::string& message_id);
  /** Whose card `card` is (the Account ID), checked like *Add* checks it but kept nowhere; why not, if it is not good. */
  Roe<std::string> CheckContactCard(const ChatContactCardFields& card);
  Roe<ThreadMessage> SendReaction(const std::string& thread_id, const std::string& target_message_id,
                                  const std::string& emoji);
  Roe<ThreadMessage> ClearReaction(const std::string& thread_id, const std::string& target_message_id,
                                   const std::string& emoji);
  /*
   * The receive path's callbacks (SetOnMessagesChanged, SetOnDeliveryNotice, SetOnBackgroundUnread, SetOnInboundMessage,
   * SetOnThreadChanged, SetOnChatOrderMoved, SetOnActionMessage, and the sibling copies') may run on a worker while the
   * session stops the mesh, and DetachFromMesh waits for them: one may post to the UI, never wait for the UI or the
   * session's thread, nor take a lock the caller of the session's StopMesh holds.
   */
  void SetOnMessagesChanged(std::function<void()> callback);
  void SetOnDeliveryNotice(std::function<void(const DeliveryNotice&)> callback);
  /** title, body, thread id, and whether the message mentions us (it alerts even in a muted group). */
  void SetOnBackgroundUnread(std::function<void(std::string, std::string, std::string, bool)> callback);
  /** (message id, thread id) of each inbound message stored, on the UI thread. */
  void SetOnInboundMessage(std::function<void(std::string, std::string)> callback);
  /** The chat a recent inbound message (or, by call id, a call summary) was stored in. */
  std::optional<std::string> ThreadOfInbound(const std::string& id) const;
  void SyncInboxFromWake(bool force);
  /** When the send of our message `message_id` still under way started; none when nothing of it is under way. */
  std::optional<int64_t> SendStartedMs(const std::string& message_id);
  void TailSyncActiveE2eThread();
  /** A direct chat is opened, or about to be used: its peer is worth reaching ahead (DirectChatEvent::Opened). */
  void NoteChatOpened(const std::string& thread_id);
  /**
   * The person asked to try now: the link view's retry, offered with `show_retry` while the link is `Waiting`. The
   * thread's peer is reached now, past the wait a failed reach left (DirectChatEvent::RetryAsked).
   */
  void NoteRetryAsked(const std::string& thread_id);
  ThreadPeerLinkView GetThreadPeerLink(const std::string& thread_id);
  void ScrollBackfill(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  void SyncWithPeer(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  void RetryGapSync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  /**
   * The person goes on without the messages a private chat is missing: its gap is over here (PeerSyncPhase::Ok), and
   * what comes of them later is still taken. Nothing for a chat in no gap; an error for one that is not private.
   */
  Roe<void> ContinueWithoutMissing(const std::string& thread_id);
  Roe<uint32_t> StartNewSecureChat(const std::string& thread_id);
  Roe<void> PauseIntegrityOnly(const std::string& thread_id);
  Roe<PskExportView> EnsurePskGenerated(const std::string& thread_id);
  Roe<PskExportView> GetPskExportView(const std::string& thread_id);
  Roe<PskSessionStatus> GetPskStatus(const std::string& thread_id);
  Roe<void> ImportPskBundleJson(const std::string& thread_id, const std::string& bundle_json);
  Roe<void> ImportPskRawBase64(const std::string& thread_id, const std::string& raw_b64);
  Roe<void> MarkPskVerified(const std::string& thread_id);
  Roe<std::string> RotatePskAndExportBundle(const std::string& thread_id);
  Roe<void> LockPublicThreadToThisDevice(const std::string& thread_id);
  Roe<PublicKeyScope> GetPublicKeyScope(const std::string& thread_id);
  Roe<bool> CanLockPublicToThisDevice(const std::string& thread_id);
  void SetSupportAccountId(std::string account_id);
  /** The PP support account's id as last set (empty: none); read-only, for what must keep that chat out (forward targets). */
  std::string SupportAccountId();
  void RegisterContactDirectEndpoints(const Contact& contact);
  /** The keys a directory entry carries for its account, each kept only when it proves to be the account's. */
  void RegisterPeerKeysFromDirectory(const core::DirectoryHit& hit);
  Roe<Contact> AddContactFromDirectoryHit(const core::DirectoryHit& hit);
  Roe<RelayDeleteResult> ClearUndeliveredOlderThan(int older_than_days);

  // --- Groups ---------------------------------------------------------------
  Roe<void> DismissLocalGroup(const std::string& group_id);
  /** The owner ends the group for everyone; its chat stays here, read-only. */
  Roe<void> DissolveGroup(const std::string& group_id);
  bool IsGroupDissolved(const std::string& group_id);
  Roe<bool> IsLocalOwner(const std::string& group_id);
  Roe<std::vector<GroupRosterMember>> ListGroupRoster(const std::string& group_id);
  bool IsMemberUnreachable(const std::string& group_id, const std::string& member_identity);
  Roe<void> LeaveGroup(const std::string& group_id);
  Roe<void> LeaveAsOwner(const std::string& group_id, const std::string& new_owner_identity);
  /** To whom the owner may hand the group (LeaveAsOwner refuses the others): anyone, or one past owner alone. */
  Roe<group_roster_sync::GroupHandOver> GroupHandOverOf(const std::string& group_id);
  Roe<std::string> OwnerIdentity(const std::string& group_id);
  bool IsOwnerUnreachable(const std::string& group_id);
  /**
   * Something `account` sent needs a newer app here (a message kept as "update to view", a newer account card): the
   * chat with it says so.
   */
  bool PeerNeedsNewerApp(const std::string& account);
  Roe<void> RenameGroupShared(const std::string& group_id, const std::string& title);
  /**
   * The group's picture for everyone (G024): a JPEG, PNG or WebP file, already made small (512 pixels fits). Who may
   * rename may set it. Blocking (network): a worker. The errors a person sees are text keys (GroupTypes.h).
   */
  Roe<void> SetGroupPicture(const std::string& group_id, const std::vector<uint8_t>& file);
  Roe<void> ClearGroupPicture(const std::string& group_id);
  /**
   * The picture to show for the group, and its id; none: its initials. From outside: bound its pixels when decoding, and
   * show the initials for one this device cannot decode. No network.
   */
  std::optional<GroupAssets::Shown> GroupPicture(const std::string& group_id);
  /** The app keeps groups' pictures (ProfileStores::group_assets): "Set picture" can be offered. */
  bool KeepsGroupPictures();
  /** GroupPicture(group_id) changed. Any thread; must not wait for the hub's. nullptr: none. */
  void SetOnGroupPictureChanged(std::function<void(const std::string& group_id)> callback);
  Roe<void> RemoveMemberByIdentity(const std::string& group_id, const std::string& member_identity);
  /** Owner-only: make a member an admin, or a member again (GroupMembershipWorkflow::SetMemberRole). */
  Roe<void> SetMemberRole(const std::string& group_id, const std::string& member_identity, MemberRole role);
  /** Owner-only: set the group Open or Managed. */
  Roe<void> SetGroupPreset(const std::string& group_id, GroupPreset preset);
  Roe<GroupPreset> GroupPresetOf(const std::string& group_id);
  /** Our role in the group (Owner by its recorded owner); none when we are not in it. */
  std::optional<MemberRole> LocalGroupRole(const std::string& group_id);
  /** The members `account` brought in, as the roster holds it now. */
  std::vector<std::string> GroupMembersAddedBy(const std::string& group_id, const std::string& account);
  /** The accounts `account` removed who are still out. */
  std::vector<std::string> GroupAccountsRemovedBy(const std::string& group_id, const std::string& account);
  /** Owner and admins: remove everyone `account` added who is ours to remove; how many removals went out. */
  Roe<size_t> RemoveEveryoneAddedBy(const std::string& group_id, const std::string& account);
  /** The owner: invite again everyone `account` removed; how many invites went out. */
  Roe<size_t> ReinviteEveryoneRemovedBy(const std::string& group_id, const std::string& account);
  /** Invite by account (someone not a contact, e.g. met in the group), per the preset. */
  Roe<void> InviteIdentity(const std::string& group_id, const std::string& account);
  // Invite links (GroupInviteLinkWorkflow).
  /** A new link to the group (per the preset); `lifetime_ms` 0, or more than 7 days: 7 days; `max_uses` 0: no limit. Blocking. */
  Roe<GroupInviteLinkWorkflow::MadeLink> MakeInviteLink(const std::string& group_id, uint64_t max_uses = 0,
                                                        int64_t lifetime_ms = 0);
  Roe<void> RevokeInviteLink(const std::string& group_id, const std::string& link_id);
  /** The group's live links (ours with their text). */
  std::vector<GroupLinkRow> GroupInviteLinks(const std::string& group_id);
  /** Our newest live link to the group whose text we keep. */
  std::optional<GroupLinkRow> OwnInviteLink(const std::string& group_id);
  /** Ask to join by a pasted, scanned or opened `pp://join/…`: the request id (JoinByLinkState follows it). */
  Roe<std::string> AskToJoinByLink(const std::string& link_text);
  /** The preview's Join: the group's chat. */
  Roe<Thread> ConfirmJoinByLink(const std::string& request_id);
  void CancelJoinByLink(const std::string& request_id);
  std::optional<GroupJoinState> JoinByLinkState(const std::string& request_id);
  std::vector<std::string> ListUnreachableMembers(const std::string& group_id);
  /**
   * Whoever the preset lets invite: send `contact_id` a normal group invite. Refuses when the roster already holds
   * kGroupMemberLimit members. Resolves the invitee, seals and writes on the calling thread: the UI thread uses
   * InviteMembersAsync.
   */
  Roe<void> InviteMember(const std::string& group_id, const std::string& contact_id);
  /** UI thread: one InviteMember per contact on a worker (a failure does not stop the rest); `done` runs on the UI thread. */
  void InviteMembersAsync(const std::string& group_id, std::vector<std::string> contact_ids,
                          std::function<void(GroupInviteBatchResult)> done);

  // --- Identity / contacts / directory --------------------------------------
  std::optional<LocalIdentity> GetIdentity();
  /** A group member's public name — what a mention inserts and a group line shows (GroupMentions.h). */
  std::string MemberPublicNameOf(const std::string& account_id);
  Roe<std::optional<Contact>> FindContactByIdentity(const std::string& identity, core::ContactIdKind kind);
  Roe<std::optional<Contact>> GetContact(const std::string& contact_id);
  std::optional<core::DirectoryHit> GetDirectoryShadow(const std::string& peer_id);
  /** Start a directory lookup for `peer_id` if none is cached or in flight; the result lands in the shadow cache. */
  void EnsureDirectoryLookup(const std::string& peer_id);

  // --- Actions --------------------------------------------------------------
  Roe<std::optional<std::string>> DispatchAction(const std::string& payload_json);
  /** UI thread: Add / Message on a directory row look the person up first (HTTP), so `done` may run later. */
  void DispatchActionAsync(const std::string& payload_json, std::function<void(Roe<std::optional<std::string>>)> done);
  void SetOnActionMessage(std::function<void(const ActionNotice& notice)> callback);

  // --- Router ---------------------------------------------------------------
  Roe<void> RouteMessage(const std::string& thread_id, const std::string& text,
                         std::optional<std::string> user_payload);
  bool ExpectsAgentWork(const std::string& thread_id, const std::string& text,
                        const std::optional<std::string>& user_payload);

  // --- Pricing --------------------------------------------------------------
  /** True when peer initiation floor > 0, relationship not open, and payment rails unavailable. */
  bool IsInitiationOutboundBlocked(const std::string& peer_identity);
  /** The peer's initiation floor as last heard (its directory row, a `payment_required`), pp_credit minor units. */
  int64_t InitiationFloorOf(const std::string& peer_identity);

  // --- What the router asks of the app ----------------------------------------
  void SetOnLocalAction(std::function<void(const std::string&, const std::optional<std::string>&)> callback);
  void SetSharedAiConfirmCallback(MessageRouter::SharedAiConfirmCallback callback);
  /** "Don't ask again" before sharing with the AI: kept for the chat across restarts. */
  void MarkSharedAiConfirmed(const std::string& thread_id);
  /** Undoes it: the next "@ai+" / "@ai++" in this chat asks again. */
  Roe<void> ClearSharedAiConfirmed(const std::string& thread_id);
  Roe<void> RouteConfirmedSharedAi(const std::string& thread_id, const std::string& text);
  bool NeedsSharedAiConfirmFor(const std::string& thread_id, const std::string& text) const;

  // --- Settings and the profile ---------------------------------------------
  void MessageStoreBytesAsync(std::function<void(uint64_t)> done);
  /** Desktop Node "Help the network" posture (for mesh UX projections). */
  bool IsHelpNetworkEnabled();

  // --- Messaging tools helpers ----------------------------------------------
  Roe<std::vector<core::DirectoryHit>> SearchPeople(const std::string& query);
  Roe<std::vector<Contact>> SearchLocalContacts(const std::string& query);
  Roe<LocalIdentity> GetLocalIdentity();
  Roe<LocalIdentity> UpdateLocalIdentity(const LocalIdentity& identity);
  /** One read-modify-write under the identity store's lock (IdentityStore::Modify); for writers off the UI thread. */
  Roe<LocalIdentity> ModifyLocalIdentity(const std::function<bool(LocalIdentity& identity)>& change);

  /**
   * Escape hatch for lifecycle / bridges that legitimately need the hub
   * (e.g. the app's config-apply slices). Prefer facade methods otherwise.
   */
  ConversationsHub& Hub() { return hub_; }

private:
  ConversationsHub& hub_;
  std::function<bool(const Thread& thread)> live_session_query_;
  std::function<bool()> any_session_live_query_;
};

} // namespace pp::messaging
