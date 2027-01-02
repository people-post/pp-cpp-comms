#include "messaging/hub/ConversationsFacade.h"

#include "messaging/GroupMentions.h"
#include "common/Utilities.h"

#include <algorithm>

#include "common/runtime/AppRuntime.h"
#include "delivery/ChatPayloadCodec.h"
#include "pricing/InitiationOffers.h"
#include "account/hub/PeopleSearch.h"
#include "messaging/hub/ConversationsHub.h"
#include "delivery/hub/OwnerKey.h"
#include "messaging/hub/SessionRuntimes.h"
#include "account/hub/ContactCardExchange.h"
#include "common/Utilities.h"
#include "messaging/types/Names.h"
#include "core/directory/DirectoryWords.h"

namespace pp::messaging {

ConversationsFacade::ConversationsFacade(ConversationsHub& hub) : hub_(hub) {}

// --- Core / lifecycle -------------------------------------------------------

MessagingView ConversationsFacade::Snapshot() {
  return ProjectMessagingView(hub_);
}

bool ConversationsFacade::HasRouter() {
  return hub_.HasRouter();
}

bool ConversationsFacade::IsInitialized() {
  return hub_.IsInitialized();
}

bool ConversationsFacade::IsMessagingReady() {
  return hub_.IsMessagingReady();
}

bool ConversationsFacade::IsMeshReady() {
  return hub_.IsMeshReady();
}

bool ConversationsFacade::DeviceOffline() {
  return hub_.NetworkOnline() == 0;
}

IThreadStore* ConversationsFacade::ThreadStore() {
  return &hub_.Store();
}

void ConversationsFacade::BindAgentInbound(AgentInboundPorts ports) {
  hub_.BindAgentInbound(std::move(ports));
}

void ConversationsFacade::SuspendMeshColdPeers() {
  hub_.SuspendMeshColdPeers();
}

// --- Inbox ------------------------------------------------------------------

const std::string& ConversationsFacade::ActiveThreadId() {
  return hub_.Inbox().ActiveThreadId();
}

Roe<Thread> ConversationsFacade::GetActiveThread() {
  return hub_.Inbox().GetActiveThread();
}

void ConversationsFacade::IncrementUnread(const std::string& thread_id) {
  hub_.Inbox().IncrementUnread(thread_id, 1, /*even_if_active=*/true); // the caller checked it is not on screen
}

Roe<std::vector<Thread>> ConversationsFacade::ListThreads() {
  return hub_.Inbox().ListThreads();
}

void ConversationsFacade::KeepThreadListed(const std::string& thread_id) {
  hub_.Inbox().KeepListed(thread_id);
}

bool ConversationsFacade::ThreadHasLiveSession(const std::string& thread_id) {
  if (thread_id.empty() || !live_session_query_) {
    return false;
  }
  auto thread = GetThread(thread_id);
  if (!thread || !*thread) {
    return false;
  }
  return live_session_query_(**thread);
}

bool ConversationsFacade::AnySessionLive() {
  return any_session_live_query_ && any_session_live_query_();
}

void ConversationsFacade::SetAnySessionLiveQuery(std::function<bool()> query) {
  any_session_live_query_ = std::move(query);
}

void ConversationsFacade::SetLiveSessionQuery(std::function<bool(const Thread& thread)> query) {
  live_session_query_ = std::move(query);
}

Roe<Thread> ConversationsFacade::OpenThread(const std::string& thread_id) {
  auto opened = hub_.Inbox().OpenThread(thread_id);
  if (opened && opened->kind == ThreadKind::Direct) {
    // Opening a chat is when a changed photo or name should show; stale ones are looked up in the background.
    for (const std::string& contact_id : opened->participant_contact_ids) {
      hub_.Runtimes(kOwner).known_people.RefreshContactProfileIfStale(contact_id);
    }
    if (opened->peer_identity_kind == "account" && !opened->peer_identity_value.empty()) {
      hub_.Runtimes(kOwner).relays.NodeRelays().ReadInvitesSoon(
          std::nullopt, opened->peer_identity_value); // our invite there: joined since?
    }
  }
  return opened;
}

Roe<void> ConversationsFacade::CloseThread(const std::string& thread_id) {
  auto closed = hub_.Inbox().CloseThread(thread_id);
  if (closed) {
    (void)hub_.ThreadPrefs().Delete(thread_id); // a deleted thread keeps no pin / mute / archive row
  }
  return closed;
}

void ConversationsFacade::ClearActiveThread() {
  hub_.Inbox().ClearActiveThread();
}

Roe<Thread> ConversationsFacade::CreateNewAiThread() {
  return hub_.Inbox().CreateNewAiThread();
}
Roe<Thread> ConversationsFacade::CreateAiThread() {
  return hub_.Inbox().CreateAiThread();
}

Roe<void> ConversationsFacade::UpdatePreview(const std::string& thread_id, const std::string& preview,
                                             const bool assistant_text) {
  return hub_.Inbox().UpdatePreview(thread_id, preview, assistant_text);
}

Roe<void> ConversationsFacade::DeleteMessageForMe(const std::string& thread_id, const std::string& message_id) {
  hub_.MeshMessaging().CancelPendingSend(message_id);
  return hub_.Inbox().DeleteMessageForMe(thread_id, message_id);
}

Roe<std::optional<ThreadMessage>> ConversationsFacade::GetMessage(const std::string& thread_id,
                                                                  const std::string& message_id) {
  return hub_.Store().GetMessage(thread_id, message_id);
}

Roe<std::vector<ThreadMessage>> ConversationsFacade::GetMessagesByGeneration(
    const std::string& thread_id, const std::vector<std::string>& generations) {
  return hub_.Store().GetMessagesByGeneration(thread_id, generations);
}

Roe<void> ConversationsFacade::DeleteMessageForEveryone(const std::string& thread_id, const std::string& message_id) {
  return hub_.DeleteMessageForEveryone(thread_id, message_id);
}

Roe<ThreadMessage> ConversationsFacade::EditMessage(const std::string& thread_id, const std::string& message_id,
                                                    const std::string& new_text, const int64_t tapped_at_ms) {
  return hub_.EditMessage(thread_id, message_id, new_text, tapped_at_ms);
}

Roe<ThreadMessage> ConversationsFacade::ResendEdit(const std::string& thread_id, const std::string& message_id) {
  return hub_.ResendEdit(thread_id, message_id);
}

bool ConversationsFacade::ChatSendHeld(const std::string& thread_id) {
  return hub_.IsMessagingReady() && hub_.MeshMessaging().ChatSendHeld(thread_id);
}

void ConversationsFacade::ResendMessageAsync(const std::string& thread_id, const std::string& message_id,
                                             std::function<void(Roe<StoredResendAnswer>)> on_done) {
  hub_.ResendMessageAsync(thread_id, message_id, std::move(on_done));
}

Roe<void> ConversationsFacade::ClearThreadHistory(const std::string& thread_id, const bool forget_memory) {
  if (auto cleared = hub_.Inbox().ClearThreadHistory(thread_id, forget_memory); !cleared) {
    return cleared.error();
  }
  // A cleared chat starts over: the next "@ai+" asks again.
  (void)ClearSharedAiConfirmed(thread_id);
  return {};
}

Roe<void> ConversationsFacade::ForgetThreadMemory(const std::string& thread_id) {
  return hub_.Inbox().ForgetThreadMemory(thread_id);
}

Roe<void> ConversationsFacade::SetThreadLocalTitle(const std::string& thread_id, const std::string& local_title) {
  return hub_.Inbox().SetThreadLocalTitle(thread_id, local_title);
}

Roe<void> ConversationsFacade::NameAiThreadFromFirstMessage(const std::string& thread_id,
                                                            const std::string& first_message) {
  return hub_.Inbox().NameAiThreadFromFirstMessage(thread_id, first_message);
}

Roe<Thread> ConversationsFacade::FindOrCreateDirectThread(const std::string& contact_id, const ThreadChannel channel) {
  return hub_.Inbox().FindOrCreateDirectThread(contact_id, channel);
}

Roe<std::vector<ThreadLocalPrefs>> ConversationsFacade::ListThreadLocalPrefs() {
  return hub_.ThreadPrefs().List();
}

Roe<ThreadLocalPrefs> ConversationsFacade::GetThreadLocalPrefs(const std::string& thread_id) {
  return hub_.ThreadPrefs().Get(thread_id);
}

Roe<void> ConversationsFacade::SetThreadLocalPrefs(const ThreadLocalPrefs& prefs) {
  return hub_.ThreadPrefs().Set(prefs);
}

void ConversationsFacade::MarkThreadRead(const std::string& thread_id) {
  hub_.Inbox().MarkThreadRead(thread_id);
}

void ConversationsFacade::NotifyThreadChanged() {
  hub_.Inbox().NotifyThreadChanged();
}

void ConversationsFacade::SetOnThreadChanged(std::function<void()> callback) {
  hub_.Inbox().SetOnThreadChanged(std::move(callback));
}

void ConversationsFacade::SetOnChatOrderMoved(std::function<void(const std::string& thread_id)> callback) {
  hub_.Inbox().SetOnChatOrderMoved(std::move(callback));
}

PeerDisplayLabel ConversationsFacade::ResolveThreadLabel(const Thread& thread) {
  return hub_.Inbox().ResolveThreadLabel(thread);
}

PeerDisplayLabel ConversationsFacade::ResolveSenderLabel(const std::string& sender_contact_id) {
  return hub_.Inbox().Labels().ResolveSender(sender_contact_id);
}

std::vector<TranscriptRow> ConversationsFacade::BuildTranscript(const std::string& thread_id,
                                                                const std::optional<int64_t> oldest_inclusive,
                                                                const std::optional<int64_t> newest_inclusive) {
  return hub_.Inbox().BuildTranscript(thread_id, oldest_inclusive, newest_inclusive);
}

TranscriptFacts ConversationsFacade::TranscriptFactsFor() {
  TranscriptFacts facts = hub_.Inbox().Facts();
  facts.member_name = [this](const std::string& account_id) { return MemberPublicNameOf(account_id); };
  if (auto identity = GetIdentity()) {
    facts.local_account = identity->account_id;
  }
  return facts;
}

std::string ConversationsFacade::MemberPublicNameOf(const std::string& account_id) {
  std::optional<Contact> contact;
  if (auto found = FindContactByIdentity(account_id, core::ContactIdKind::Account); found && *found) {
    contact = **found;
  }
  return MemberPublicName(account_id, hub_.Runtimes(kOwner).known_people.KeptCardNickname(account_id), contact);
}

const std::string& ConversationsFacade::ProfileDataDir() const {
  return hub_.ProfileDataDir();
}

bool ConversationsFacade::HasLocalMessagesBefore(const std::string& thread_id, const int64_t before_display_order) {
  return hub_.Inbox().HasLocalMessagesBefore(thread_id, before_display_order);
}

int ConversationsFacade::SumUnread() {
  return hub_.Inbox().SumUnread();
}

std::optional<int> ConversationsFacade::SumUnreadIfKnown() {
  return hub_.Inbox().SumUnreadIfKnown();
}

// --- Store ------------------------------------------------------------------

Roe<std::optional<Thread>> ConversationsFacade::GetThread(const std::string& thread_id) {
  return hub_.Store().GetThread(thread_id);
}

Roe<std::vector<ThreadMessage>> ConversationsFacade::GetMessagesPage(const std::string& thread_id,
                                                                     const std::optional<int64_t> before,
                                                                     const int limit) {
  return hub_.Store().GetMessagesPage(thread_id, before, limit);
}

Roe<std::vector<ThreadMessage>> ConversationsFacade::GetMessages(const std::string& thread_id) {
  return hub_.Store().GetMessages(thread_id);
}

Roe<ThreadMessage> ConversationsFacade::AppendMessage(const ThreadMessage& message) {
  return hub_.Store().AppendMessage(message);
}

Roe<bool> ConversationsFacade::UpdateMessage(const ThreadMessage& message) {
  return hub_.Store().UpdateMessage(message);
}

Roe<uint32_t> ConversationsFacade::GetChatTargetSessionEpoch(const std::string& thread_id) {
  return hub_.Store().GetChatTargetSessionEpoch(thread_id);
}

Roe<PeerSyncState> ConversationsFacade::GetPeerSyncState(const std::string& thread_id, const uint32_t epoch) {
  return hub_.Store().GetPeerSyncState(thread_id, epoch);
}

// --- P2P --------------------------------------------------------------------

void ConversationsFacade::MaybeTailSync(const std::string& thread_id) {
  hub_.MeshMessaging().MaybeTailSync(thread_id);
}

Roe<ThreadMessage> ConversationsFacade::SendUserMessage(const std::string& thread_id, const std::string& text,
                                                        SendRelayOptions opts) {
  return hub_.MeshMessaging().SendUserMessage(thread_id, text, opts);
}

Roe<ThreadMessage> ConversationsFacade::SendGroupMessage(const std::string& thread_id, const std::string& text,
                                                         SendRelayOptions opts) {
  return hub_.MeshMessaging().SendGroupMessage(thread_id, text, opts);
}

Roe<ThreadMessage> ConversationsFacade::SendGroupText(const std::string& thread_id, const std::string& text,
                                                      std::vector<TextSpan> spans) {
  if (auto checked = text_spans::CheckStructure(spans); !checked) {
    return checked.error();
  }
  spans = text_spans::KeepValidRanges(text, std::move(spans));
  SendRelayOptions opts;
  if (!spans.empty()) {
    opts.payload_json = text_spans::ToPayloadJson(text, spans);
  }
  return hub_.MeshMessaging().SendGroupMessage(thread_id, text, opts);
}

std::set<std::string> ConversationsFacade::ThreadsWithMentions() {
  IThreadMentionsStore* mentions = hub_.ThreadMentions();
  if (!mentions) {
    return {};
  }
  auto threads = mentions->Threads();
  return threads ? std::move(*threads) : std::set<std::string>{};
}

std::map<std::string, int> ConversationsFacade::MentionCounts() {
  IThreadMentionsStore* mentions = hub_.ThreadMentions();
  if (!mentions) {
    return {};
  }
  auto counts = mentions->Counts();
  return counts ? std::move(*counts) : std::map<std::string, int>{};
}

std::optional<std::string> ConversationsFacade::OldestMention(const std::string& thread_id) {
  IThreadMentionsStore* mentions = hub_.ThreadMentions();
  if (!mentions) {
    return std::nullopt;
  }
  auto oldest = mentions->Oldest(thread_id);
  return oldest ? *oldest : std::nullopt;
}

std::optional<IThreadMentionsStore::Mention> ConversationsFacade::LatestMention() {
  IThreadMentionsStore* mentions = hub_.ThreadMentions();
  if (!mentions) {
    return std::nullopt;
  }
  auto latest = mentions->Latest();
  return latest ? *latest : std::nullopt;
}

Roe<ThreadMessage> ConversationsFacade::ShareContact(const std::string& thread_id, const std::string& contact_id) {
  return hub_.ShareContact(thread_id, contact_id);
}

ContactShareResult ConversationsFacade::ShareContactStaged(const std::string& thread_id,
                                                           const std::string& contact_id) {
  return hub_.ShareContactStaged(thread_id, contact_id);
}

Roe<Contact> ConversationsFacade::AddContactFromCard(const std::string& thread_id, const std::string& message_id) {
  if (!hub_.IsInitialized()) {
    return Error("Messaging not ready");
  }
  auto message = GetMessage(thread_id, message_id);
  if (!message || !*message || (*message)->content_type != ChatContentType::ContactCard) {
    return Error("Not a contact card");
  }
  auto fields = ChatPayloadCodec::DecodeContactCardJson((*message)->payload_json);
  if (!fields) {
    return fields.error();
  }
  return hub_.Runtimes(kOwner).known_people.Cards(kOwner)->Add(*fields, util::NowUnixMs());
}

Roe<std::string> ConversationsFacade::CheckContactCard(const ChatContactCardFields& card) {
  return ContactCardExchange::Check(card, util::NowUnixMs());
}

Roe<ThreadMessage> ConversationsFacade::SendReaction(const std::string& thread_id, const std::string& target_message_id,
                                                     const std::string& emoji) {
  return hub_.MeshMessaging().SendReaction(thread_id, target_message_id, emoji);
}

Roe<ThreadMessage> ConversationsFacade::ClearReaction(const std::string& thread_id,
                                                      const std::string& target_message_id, const std::string& emoji) {
  return hub_.MeshMessaging().ClearReaction(thread_id, target_message_id, emoji);
}

void ConversationsFacade::SetOnMessagesChanged(std::function<void()> callback) {
  hub_.MeshMessaging().SetOnMessagesChanged(std::move(callback));
}

void ConversationsFacade::SetOnDeliveryNotice(std::function<void(const DeliveryNotice&)> callback) {
  hub_.MeshMessaging().SetOnDeliveryNotice(std::move(callback));
}

void ConversationsFacade::SetOnInboundMessage(std::function<void(std::string, std::string)> callback) {
  hub_.MeshMessaging().SetOnInboundMessage(std::move(callback));
}

std::optional<std::string> ConversationsFacade::ThreadOfInbound(const std::string& id) const {
  return hub_.MeshMessaging().ThreadOfInbound(id);
}

void ConversationsFacade::SetOnBackgroundUnread(
    std::function<void(std::string, std::string, std::string, bool)> callback) {
  hub_.MeshMessaging().SetOnBackgroundUnread(std::move(callback));
}

void ConversationsFacade::SyncInboxFromWake(const bool force) {
  hub_.MeshMessaging().SyncInboxFromWake(force);
}

std::optional<int64_t> ConversationsFacade::SendStartedMs(const std::string& message_id) {
  return hub_.MeshMessaging().SendStartedMs(message_id);
}

void ConversationsFacade::TailSyncActiveE2eThread() {
  hub_.MeshMessaging().TailSyncActiveE2eThread();
}

void ConversationsFacade::NoteChatOpened(const std::string& thread_id) {
  hub_.MeshMessaging().NoteChatOpened(thread_id);
}

void ConversationsFacade::NoteRetryAsked(const std::string& thread_id) {
  hub_.MeshMessaging().NoteRetryAsked(thread_id);
}

ThreadPeerLinkView ConversationsFacade::GetThreadPeerLink(const std::string& thread_id) {
  return hub_.MeshMessaging().GetThreadPeerLink(thread_id);
}

void ConversationsFacade::ScrollBackfill(const std::string& thread_id,
                                         std::function<void(Roe<ChatSyncResult>)> on_done) {
  hub_.MeshMessaging().ScrollBackfill(thread_id, std::move(on_done));
}

void ConversationsFacade::SyncWithPeer(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done) {
  hub_.MeshMessaging().SyncWithPeer(thread_id, std::move(on_done));
}

void ConversationsFacade::RetryGapSync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done) {
  hub_.MeshMessaging().RetryGapSync(thread_id, std::move(on_done));
}

Roe<void> ConversationsFacade::ContinueWithoutMissing(const std::string& thread_id) {
  return hub_.MeshMessaging().ContinueWithoutMissing(thread_id);
}

Roe<uint32_t> ConversationsFacade::StartNewSecureChat(const std::string& thread_id) {
  return hub_.MeshMessaging().StartNewSecureChat(thread_id);
}

Roe<void> ConversationsFacade::PauseIntegrityOnly(const std::string& thread_id) {
  return hub_.MeshMessaging().PauseIntegrityOnly(thread_id);
}

Roe<PskExportView> ConversationsFacade::EnsurePskGenerated(const std::string& thread_id) {
  return hub_.MeshMessaging().EnsurePskGenerated(thread_id);
}

Roe<PskExportView> ConversationsFacade::GetPskExportView(const std::string& thread_id) {
  return hub_.MeshMessaging().GetPskExportView(thread_id);
}

Roe<PskSessionStatus> ConversationsFacade::GetPskStatus(const std::string& thread_id) {
  return hub_.MeshMessaging().GetPskStatus(thread_id);
}

Roe<void> ConversationsFacade::ImportPskBundleJson(const std::string& thread_id, const std::string& bundle_json) {
  return hub_.MeshMessaging().ImportPskBundleJson(thread_id, bundle_json);
}

Roe<void> ConversationsFacade::ImportPskRawBase64(const std::string& thread_id, const std::string& raw_b64) {
  return hub_.MeshMessaging().ImportPskRawBase64(thread_id, raw_b64);
}

Roe<void> ConversationsFacade::MarkPskVerified(const std::string& thread_id) {
  return hub_.MeshMessaging().MarkPskVerified(thread_id);
}

Roe<std::string> ConversationsFacade::RotatePskAndExportBundle(const std::string& thread_id) {
  return hub_.MeshMessaging().RotatePskAndExportBundle(thread_id);
}

Roe<void> ConversationsFacade::LockPublicThreadToThisDevice(const std::string& thread_id) {
  return hub_.MeshMessaging().LockPublicThreadToThisDevice(thread_id);
}

Roe<PublicKeyScope> ConversationsFacade::GetPublicKeyScope(const std::string& thread_id) {
  return hub_.MeshMessaging().GetPublicKeyScope(thread_id);
}

Roe<bool> ConversationsFacade::CanLockPublicToThisDevice(const std::string& thread_id) {
  return hub_.MeshMessaging().CanLockPublicToThisDevice(thread_id);
}

void ConversationsFacade::SetSupportAccountId(std::string account_id) {
  hub_.MeshMessaging().SetSupportAccountId(std::move(account_id));
}

std::string ConversationsFacade::SupportAccountId() {
  return hub_.MeshMessaging().SupportAccountId();
}

void ConversationsFacade::RegisterContactDirectEndpoints(const Contact& contact) {
  hub_.MeshMessaging().RegisterContactDirectEndpoints(contact);
}

void ConversationsFacade::RegisterPeerKeysFromDirectory(const core::DirectoryHit& hit) {
  hub_.MeshMessaging().RegisterPeerKeysFromDirectory(hit);
}

Roe<Contact> ConversationsFacade::AddContactFromDirectoryHit(const core::DirectoryHit& hit) {
  return hub_.Contacts().AddFromDirectoryHit(hit);
}

Roe<RelayDeleteResult> ConversationsFacade::ClearUndeliveredOlderThan(const int older_than_days) {
  return hub_.MeshMessaging().ClearUndeliveredOlderThan(older_than_days);
}

// --- Groups -----------------------------------------------------------------

Roe<void> ConversationsFacade::DismissLocalGroup(const std::string& group_id) {
  return hub_.Groups().DismissLocalGroup(group_id);
}

Roe<void> ConversationsFacade::DissolveGroup(const std::string& group_id) {
  return hub_.Groups().DissolveGroup(group_id);
}

bool ConversationsFacade::IsGroupDissolved(const std::string& group_id) {
  return hub_.Groups().IsDissolved(group_id);
}

Roe<bool> ConversationsFacade::IsLocalOwner(const std::string& group_id) {
  return hub_.Groups().IsLocalOwner(group_id);
}

Roe<std::vector<GroupRosterMember>> ConversationsFacade::ListGroupRoster(const std::string& group_id) {
  return hub_.Groups().ListRoster(group_id);
}

bool ConversationsFacade::IsMemberUnreachable(const std::string& group_id, const std::string& member_identity) {
  return hub_.Groups().IsMemberUnreachable(group_id, member_identity);
}

Roe<void> ConversationsFacade::LeaveGroup(const std::string& group_id) {
  return hub_.Groups().LeaveGroup(group_id);
}

Roe<void> ConversationsFacade::LeaveAsOwner(const std::string& group_id, const std::string& new_owner_identity) {
  return hub_.Groups().LeaveAsOwner(group_id, new_owner_identity);
}

Roe<group_roster_sync::GroupHandOver> ConversationsFacade::GroupHandOverOf(const std::string& group_id) {
  return hub_.Groups().HandOverOf(group_id);
}

Roe<std::string> ConversationsFacade::OwnerIdentity(const std::string& group_id) {
  return hub_.Groups().OwnerIdentity(group_id);
}

bool ConversationsFacade::IsOwnerUnreachable(const std::string& group_id) {
  return hub_.Groups().IsOwnerUnreachable(group_id);
}

Roe<void> ConversationsFacade::RenameGroupShared(const std::string& group_id, const std::string& title) {
  return hub_.Groups().RenameGroupShared(group_id, title);
}

Roe<void> ConversationsFacade::SetGroupPicture(const std::string& group_id, const std::vector<uint8_t>& file) {
  const std::shared_ptr<GroupAssets> pictures = hub_.GroupPictures();
  return pictures ? pictures->SetPicture(group_id, file) : Roe<void>(Error(kGroupPictureUnreachableError));
}

Roe<void> ConversationsFacade::ClearGroupPicture(const std::string& group_id) {
  const std::shared_ptr<GroupAssets> pictures = hub_.GroupPictures();
  return pictures ? pictures->ClearPicture(group_id) : Roe<void>(Error(kGroupPictureUnreachableError));
}

std::optional<GroupAssets::Shown> ConversationsFacade::GroupPicture(const std::string& group_id) {
  const std::shared_ptr<GroupAssets> pictures = hub_.GroupPictures();
  return pictures ? pictures->Picture(group_id) : std::nullopt;
}

bool ConversationsFacade::KeepsGroupPictures() {
  return hub_.GroupPictures() != nullptr;
}

void ConversationsFacade::SetOnGroupPictureChanged(std::function<void(const std::string& group_id)> callback) {
  hub_.SetOnGroupPictureChanged(std::move(callback));
}

Roe<void> ConversationsFacade::RemoveMemberByIdentity(const std::string& group_id, const std::string& member_identity) {
  return hub_.Groups().RemoveMemberByIdentity(group_id, member_identity);
}

Roe<void> ConversationsFacade::SetMemberRole(const std::string& group_id, const std::string& member_identity,
                                             const MemberRole role) {
  return hub_.Groups().SetMemberRole(group_id, member_identity, role);
}

Roe<void> ConversationsFacade::SetGroupPreset(const std::string& group_id, const GroupPreset preset) {
  return hub_.Groups().SetGroupPreset(group_id, preset);
}

Roe<GroupPreset> ConversationsFacade::GroupPresetOf(const std::string& group_id) {
  return hub_.Groups().GroupPresetOf(group_id);
}

std::optional<MemberRole> ConversationsFacade::LocalGroupRole(const std::string& group_id) {
  return hub_.Groups().LocalRole(group_id);
}

std::vector<std::string> ConversationsFacade::GroupMembersAddedBy(const std::string& group_id,
                                                                  const std::string& account) {
  return hub_.Groups().MembersAddedBy(group_id, account);
}

std::vector<std::string> ConversationsFacade::GroupAccountsRemovedBy(const std::string& group_id,
                                                                     const std::string& account) {
  return hub_.Groups().AccountsRemovedBy(group_id, account);
}

Roe<size_t> ConversationsFacade::RemoveEveryoneAddedBy(const std::string& group_id, const std::string& account) {
  auto removed = hub_.Groups().RemoveEveryoneAddedBy(group_id, account);
  NotifyThreadChanged();
  return removed;
}

Roe<size_t> ConversationsFacade::ReinviteEveryoneRemovedBy(const std::string& group_id, const std::string& account) {
  return hub_.Groups().ReinviteEveryoneRemovedBy(group_id, account);
}

Roe<void> ConversationsFacade::InviteIdentity(const std::string& group_id, const std::string& account) {
  if (auto contact = FindContactByIdentity(account, core::ContactIdKind::Account); contact && *contact) {
    return InviteMember(group_id, (*contact)->id);
  }
  return hub_.Groups().InviteByIdentity(group_id, account);
}

namespace {

constexpr const char kLinksNotReady[] = "Messaging is not ready";

} // namespace

Roe<GroupInviteLinkWorkflow::MadeLink> ConversationsFacade::MakeInviteLink(const std::string& group_id,
                                                                           const uint64_t max_uses,
                                                                           const int64_t lifetime_ms) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  if (!links) {
    return Error(kLinksNotReady);
  }
  return links->MakeLink(group_id, max_uses, lifetime_ms);
}

Roe<void> ConversationsFacade::RevokeInviteLink(const std::string& group_id, const std::string& link_id) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  if (!links) {
    return Error(kLinksNotReady);
  }
  return links->RevokeLink(group_id, link_id);
}

std::vector<GroupLinkRow> ConversationsFacade::GroupInviteLinks(const std::string& group_id) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  return links ? links->LiveLinks(group_id) : std::vector<GroupLinkRow>{};
}

std::optional<GroupLinkRow> ConversationsFacade::OwnInviteLink(const std::string& group_id) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  return links ? links->OwnLiveLink(group_id) : std::nullopt;
}

Roe<std::string> ConversationsFacade::AskToJoinByLink(const std::string& link_text) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  if (!links) {
    return Error(kLinksNotReady);
  }
  return links->AskToJoin(link_text);
}

Roe<Thread> ConversationsFacade::ConfirmJoinByLink(const std::string& request_id) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  if (!links) {
    return Error(kLinksNotReady);
  }
  return links->ConfirmJoin(request_id);
}

void ConversationsFacade::CancelJoinByLink(const std::string& request_id) {
  if (GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull()) {
    links->CancelJoin(request_id);
  }
}

std::optional<GroupJoinState> ConversationsFacade::JoinByLinkState(const std::string& request_id) {
  GroupInviteLinkWorkflow* links = hub_.GroupLinksOrNull();
  return links ? links->JoinState(request_id) : std::nullopt;
}

std::vector<std::string> ConversationsFacade::ListUnreachableMembers(const std::string& group_id) {
  return hub_.Groups().ListUnreachable(group_id);
}

Roe<void> ConversationsFacade::InviteMember(const std::string& group_id, const std::string& contact_id) {
  auto roster = hub_.Groups().ListRoster(group_id);
  if (!roster) {
    return roster.error();
  }
  // A re-invite (already on the roster) takes no new seat.
  std::vector<std::string> contact_keys{contact_id};
  if (auto contact = GetContact(contact_id); contact && *contact) {
    for (const core::ContactId& id : (*contact)->ids) {
      contact_keys.push_back(id.value);
    }
  }
  const bool on_roster = std::any_of(roster->begin(), roster->end(), [&](const GroupRosterMember& member) {
    return std::find(contact_keys.begin(), contact_keys.end(), member.contact_id) != contact_keys.end() ||
           std::find(contact_keys.begin(), contact_keys.end(), member.member_identity) != contact_keys.end();
  });
  if (!on_roster) {
    if (auto room = CheckGroupHasRoom(roster->size()); !room) {
      return room.error();
    }
  }
  return hub_.Groups().InviteMember(group_id, contact_id);
}

void ConversationsFacade::InviteMembersAsync(const std::string& group_id, std::vector<std::string> contact_ids,
                                             std::function<void(GroupInviteBatchResult)> done) {
  AppRuntime::PostWorkerAndReplyOnUI<GroupInviteBatchResult>(
      WorkerLane::Normal,
      [this, group_id, contact_ids = std::move(contact_ids)]() {
        return InviteEach(contact_ids, [&](const std::string& contact_id) -> Roe<void> {
          // Locked or quitting while the batch runs: the rest are not sent.
          if (AppRuntime::IsShuttingDown() || !hub_.IsInitialized()) {
            return Error("Messaging not ready");
          }
          return InviteMember(group_id, contact_id);
        });
      },
      [done = std::move(done)](GroupInviteBatchResult result) {
        if (done) {
          done(std::move(result));
        }
      });
}

// --- Identity / contacts / directory ----------------------------------------

std::optional<LocalIdentity> ConversationsFacade::GetIdentity() {
  if (auto identity = hub_.Identity().Get()) {
    return *identity;
  }
  return std::nullopt;
}

Roe<std::optional<Contact>> ConversationsFacade::FindContactByIdentity(const std::string& identity,
                                                                       const core::ContactIdKind kind) {
  return hub_.Contacts().FindByIdentity(identity, kind);
}

Roe<std::optional<Contact>> ConversationsFacade::GetContact(const std::string& contact_id) {
  return hub_.Contacts().Get(contact_id);
}

std::optional<core::DirectoryHit> ConversationsFacade::GetDirectoryShadow(const std::string& peer_id) {
  return hub_.DirectoryShadows().Get(peer_id);
}

void ConversationsFacade::EnsureDirectoryLookup(const std::string& peer_id) {
  hub_.DirectoryShadows().EnsureLookup(peer_id);
}

// --- Actions ----------------------------------------------------------------

Roe<std::optional<std::string>> ConversationsFacade::DispatchAction(const std::string& payload_json) {
  return hub_.Actions().Dispatch(payload_json);
}

void ConversationsFacade::DispatchActionAsync(const std::string& payload_json,
                                              std::function<void(Roe<std::optional<std::string>>)> done) {
  hub_.Actions().DispatchAsync(payload_json, std::move(done));
}

void ConversationsFacade::SetOnActionMessage(std::function<void(const ActionNotice& notice)> callback) {
  hub_.Actions().SetOnActionMessage(std::move(callback));
}

// --- Router -----------------------------------------------------------------

Roe<void> ConversationsFacade::RouteMessage(const std::string& thread_id, const std::string& text,
                                            std::optional<std::string> user_payload) {
  if (!hub_.HasRouter()) {
    return Error("Messaging not ready");
  }
  return hub_.Router().Route(thread_id, text, std::move(user_payload));
}

bool ConversationsFacade::ExpectsAgentWork(const std::string& thread_id, const std::string& text,
                                           const std::optional<std::string>& user_payload) {
  return hub_.HasRouter() && hub_.Router().ExpectsAgentWork(thread_id, text, user_payload);
}

void ConversationsFacade::SetOnLocalAction(
    std::function<void(const std::string&, const std::optional<std::string>&)> callback) {
  hub_.Router().SetOnLocalAction(std::move(callback));
}

void ConversationsFacade::SetSharedAiConfirmCallback(MessageRouter::SharedAiConfirmCallback callback) {
  hub_.Router().SetSharedAiConfirmCallback(std::move(callback));
}

Roe<void> ConversationsFacade::RouteConfirmedSharedAi(const std::string& thread_id, const std::string& text) {
  if (!hub_.HasRouter()) {
    return Error("Router not ready");
  }
  return hub_.Router().RouteConfirmedSharedAi(thread_id, text);
}

bool ConversationsFacade::NeedsSharedAiConfirmFor(const std::string& thread_id, const std::string& text) const {
  return hub_.HasRouter() && hub_.Router().NeedsSharedAiConfirmFor(thread_id, text);
}

void ConversationsFacade::MarkSharedAiConfirmed(const std::string& thread_id) {
  hub_.Router().MarkSharedAiConfirmed(thread_id);
  // Kept per chat, so the next session does not ask again. A failed write leaves the tick for this session only.
  if (auto prefs = hub_.ThreadPrefs().Get(thread_id); prefs && !prefs->share_ai_confirmed) {
    prefs->share_ai_confirmed = true;
    (void)hub_.ThreadPrefs().Set(*prefs);
  }
}

Roe<void> ConversationsFacade::ClearSharedAiConfirmed(const std::string& thread_id) {
  hub_.Router().ClearSharedAiConfirmed(thread_id);
  auto prefs = hub_.ThreadPrefs().Get(thread_id);
  if (!prefs) {
    return prefs.error();
  }
  if (!prefs->share_ai_confirmed) {
    return {};
  }
  prefs->share_ai_confirmed = false;
  return hub_.ThreadPrefs().Set(*prefs);
}

bool ConversationsFacade::PeerNeedsNewerApp(const std::string& account) {
  auto* mesh = hub_.MeshMessagingOrNull();
  return mesh && !account.empty() && mesh->PeerNeedsNewerApp(account);
}

bool ConversationsFacade::IsInitiationOutboundBlocked(const std::string& peer_identity) {
  if (peer_identity.empty()) {
    return false;
  }
  return !InitiationOfferDue(hub_.InitiationBilling(), peer_identity); // no book (no profile open): nothing is due
}

int64_t ConversationsFacade::InitiationFloorOf(const std::string& peer_identity) {
  auto* store = hub_.InitiationBilling();
  return store && !peer_identity.empty() ? store->Get(peer_identity).floor_minor : 0;
}

// --- Settings / profile helpers ---------------------------------------------

void ConversationsFacade::MessageStoreBytesAsync(std::function<void(uint64_t)> done) {
  AppRuntime::PostWorkerAndReplyOnUI<uint64_t>(
      WorkerLane::Normal,
      [this]() -> uint64_t {
        if (AppRuntime::IsShuttingDown() || !hub_.IsInitialized()) {
          return 0;
        }
        return hub_.MessageStoreBytes();
      },
      [done = std::move(done)](const uint64_t bytes) {
        if (done) {
          done(bytes);
        }
      });
}

namespace {} // namespace

bool ConversationsFacade::IsHelpNetworkEnabled() {
  return hub_.IsHelpNetworkEnabled();
}

// --- Messaging tools helpers ------------------------------------------------

Roe<std::vector<core::DirectoryHit>> ConversationsFacade::SearchPeople(const std::string& query) {
  return SearchDirectoryPeople(hub_.Runtimes(kOwner).known_people.PeopleSearch(), query);
}

Roe<std::vector<Contact>> ConversationsFacade::SearchLocalContacts(const std::string& query) {
  return hub_.Contacts().SearchLocal(query);
}

Roe<LocalIdentity> ConversationsFacade::GetLocalIdentity() {
  return hub_.Identity().Get();
}

Roe<LocalIdentity> ConversationsFacade::UpdateLocalIdentity(const LocalIdentity& identity) {
  return hub_.Identity().Update(identity);
}

Roe<LocalIdentity> ConversationsFacade::ModifyLocalIdentity(
    const std::function<bool(LocalIdentity& identity)>& change) {
  return hub_.Identity().Modify(change);
}

} // namespace pp::messaging
