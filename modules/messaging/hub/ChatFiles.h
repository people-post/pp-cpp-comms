#pragma once

#include "content/CasStore.h"
#include "content/LargeTransferLane.h"
#include "conversation/types/ThreadTypes.h"
#include "delivery/types/ChatPayloadTypes.h"
#include "delivery/types/MessageRecordTypes.h"
#include "messaging/AttachmentDownloadPolicy.h"
#include "messaging/AttachmentLimits.h"
#include "messaging/AttachmentSuppressionStore.h"
#include "messaging/FileAsk.h"
#include "messaging/attachments/AttachmentClient.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "messaging/attachments/OutgoingAttachmentStore.h"
#include "messaging/attachments/RelayFilesOfOurs.h"
#include "messaging/attachments/StoredAttachments.h"
#include "messaging/hub/HubPolicyPrefs.h"
#include "messaging/types/OutgoingAttachment.h"
#include "core/crypto/CryptoTypes.h"
#include "core/net/BlobQuota.h"
#include "core/net/OrgBackendClients.h"
#include "common/Error.h"
#include "common/Lifetime.h"
#include "common/Module.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::core {
class ProfileSecretsEngine;
} // namespace pp::core

namespace pp::account {
class OwnAccount;
} // namespace pp::account

namespace pp::delivery {
struct OwnerKey;
class RelayAccess;
class SystemControlRegistry;
} // namespace pp::delivery

namespace pp::content {
class NodeRelayStore;
} // namespace pp::content

namespace pp::conversation {
class IGroupRosterStore;
class IThreadStore;
} // namespace pp::conversation

namespace pp::messaging {

class FileAskAnswerer;
class InboxController;
class MeshDeliveryOrchestrator;
class TransferWait;

/**
 * The files of the chats: sending one and sending it again from what is staged, downloading, asking its sender for one
 * the fetch could not get and answering such asks, this device's copies (Me → Storage), our files on the relay and the
 * warning when that space fills, and the callbacks the pages hear all of it by.
 *
 * It owns what runs them: the lane of large transfers, the download workflow (AttachmentFetchWorkflow), the answers to
 * asks (FileAskAnswerer). It is the conversations hub's, for the hub's life, because a sent file is a message: it reaches
 * the hub's orchestrator, inbox and the profile's stores through Ports, each asked when it is used. The app's
 * composition root takes it from the hub (ConversationsHub::Files) and hands it to its pages beside the session's parts.
 *
 * Open from the hub's Initialize to its Shutdown. While closed a send, a resume, an ask and a question to the relay are
 * refused, a list is empty, a cancel does nothing, and a callback set then is kept for the next opening.
 *
 * Threads: a page's on the UI thread; a method that blocks says so (a worker); a send's and a resume's `on_done` on a
 * worker, or at once when refused; the callbacks on the UI thread. Stop ends the lane's threads and waits for them.
 */
class ChatFiles : public Module {
public:
  /** What the owner answers for it. Set once (SetPorts), before the profile opens; a port not set answers no / none. */
  struct Ports {
    /** The profile is open (the hub initialized), messaging is up, the owner shuts down. Any thread. */
    std::function<bool()> initialized;
    std::function<bool()> messaging_ready;
    std::function<bool()> stopping;
    /** The profile's stores and identity (null: none open). Any thread. */
    std::function<IThreadStore*()> threads;
    std::function<ContactsStore*()> contacts;
    std::function<IdentityStore*()> identity;
    std::function<IGroupRosterStore*()> rosters;
    /** Null while messaging is down. Any thread. */
    std::function<MeshDeliveryOrchestrator*()> messaging;
    std::function<InboxController*()> inbox;
    /** The profile's vault (null: not bound). */
    std::function<ProfileSecretsEngine*()> secrets;
    /** A phone: the kind of network decides what downloads by itself. */
    std::function<bool()> mobile;
    /** Whether automatic downloads wait for a call or a live session (null: never). */
    std::function<const TransferWait*()> transfer_wait;
  };

  /** All outlive this. */
  ChatFiles(RelayAccess& relays, OwnAccount& own_account, SystemControlRegistry& system_controls);
  ~ChatFiles();

  // --- Sending ----------------------------------------------------------------------------
  /**
   * Send prepared bytes (a shrunk picture, an original with its location removed). Checked here, before anything is
   * encrypted: the size against CurrentAttachmentLimits(), and the send pace (AttachmentLimits::send_max_per_minute).
   */
  void SendAttachmentAsync(const std::string& thread_id, OutgoingAttachment attachment,
                           std::function<void(Roe<ThreadMessage>)> on_done,
                           std::function<bool(uint64_t done, uint64_t total)> progress = {},
                           std::shared_ptr<const std::atomic<bool>> cancelled = {});
  /**
   * Send again an attachment whose send failed (also after the app was killed): the same staged ciphertext and
   * key, from the stage it stopped at. When nothing is left to send from, the error says to pick the file again.
   */
  void ResumeAttachmentAsync(const std::string& thread_id, const std::string& record_id,
                             std::function<void(Roe<ThreadMessage>)> on_done,
                             std::function<bool(uint64_t done, uint64_t total)> progress = {},
                             std::shared_ptr<const std::atomic<bool>> cancelled = {});
  /** Attachments of this thread whose send did not finish and whose staged ciphertext is still there. */
  std::vector<OutgoingAttachmentRecord> PendingOutgoingAttachments(const std::string& thread_id);
  /** The same list, or none when it cannot be told (locked, no profile, the folder or a record unreadable). Read-only. */
  std::optional<std::vector<OutgoingAttachmentRecord>> PendingOutgoingAttachmentsChecked(const std::string& thread_id);
  /** Drop a staged attachment (the person gave up on it). */
  void DiscardOutgoingAttachment(const std::string& record_id);
  /** At start: staged sends older than a day and half-finished downloads go. */
  void CleanStaleAttachmentFiles();
  /** Every size / pace / warning number for attachments; one source so a member tier can replace it later. */
  AttachmentLimits CurrentAttachmentLimits() const;

  // --- Downloading --------------------------------------------------------------------------
  /** Queue the thread's attachments not here yet (by the download policy). */
  void EnsureThreadAttachments(const std::string& thread_id);
  void RequestAttachmentDownload(const std::string& thread_id, const std::string& message_id);
  void RetryAttachmentDownload(const std::string& thread_id, const std::string& message_id);
  /** A tap on a download's ring: it stops and becomes a Download row (AttachmentFetchWorkflow::CancelDownload). */
  void CancelAttachmentDownload(const std::string& thread_id, const std::string& message_id);
  /** The percent of the download with JobKeyFor's `key` now (-1: waiting or none). */
  int AttachmentProgressForKey(const std::string& key) const;
  /** True once after an attachment download changed since the last call: the next chat sync's cause (metrics only). */
  bool TakeAttachmentChange() { return change_pending_.exchange(false); }
  /** The chat page was left: its preview requests not started yet go (AttachmentFetchWorkflow::CancelChatPreviews). */
  void CancelChatPreviews();

  // --- Asking the sender ------------------------------------------------------------------
  /**
   * The person asks the sender for a received file the fetch could not get (projects/file-delivery DESIGN.md § The
   * file ask): a file ask to the sender's account, once a day per file unless the place last offered failed. The offer
   * comes back on the control lane; the file is fetched again from its place then. An error says why no ask went, its
   * code a FileAskBlocked (types/FileAskBlocked.h): the sender's app cannot answer one (the file is no longer
   * available), asked already today, not a received file; any other code is a failure the person cannot act on.
   * Blocks briefly (a lane send): a worker.
   */
  Roe<void> AskForFile(const std::string& thread_id, const std::string& message_id);
  /**
   * The sender's last answer to an ask about the message's file that gave no place (gone, busy, cannot_place). The
   * transcript carries it too (TranscriptAttachmentView::ask), with whether an ask may go and when one went; the chat
   * hears the messages-changed signal when the person asks and when a refusal comes for a file this device asked about.
   */
  std::optional<FileOffer> FileAskRefusal(const std::string& thread_id, const std::string& message_id);

  // --- This device's copies: opening one, a picture for the AI ------------------------------
  struct AttachmentInfo {
    std::string mime;
    uint64_t byte_length = 0;
  };
  /** Declared type and size of an attachment message (none: not an attachment). */
  std::optional<AttachmentInfo> AttachmentInfoForMessage(const std::string& thread_id, const std::string& message_id);
  /** `made_view` (optional) is set when this call had to create the view file (it did not exist yet). */
  std::optional<std::string> AttachmentLocalPathForMessage(const std::string& thread_id, const std::string& message_id,
                                                           bool* made_view = nullptr);
  /** The same file under the sender's name (AttachmentNamedOpenPath): what the system viewer is handed. */
  std::optional<std::string> AttachmentOpenPathForMessage(const std::string& thread_id, const std::string& message_id,
                                                          bool* made_view = nullptr);
  /** The file is not of a kind that is safe to open by itself: the person is asked first (also when it is not known). */
  bool AttachmentOpenNeedsConfirmForMessage(const std::string& thread_id, const std::string& message_id);
  /**
   * The size on disk of this device's stored copy of an attachment's bytes (encrypted, as held here); 0 when it has none
   * (never downloaded, cleaned away). A stat of the content store: nothing is read or decrypted.
   */
  uint64_t AttachmentStoredBytes(const std::vector<uint8_t>& content_hash);
  /**
   * The whole plaintext of a stored attachment, decrypted into memory (not written anywhere); fails when it is not
   * stored, cannot be read, or the profile is locked. For sending the same bytes on (a forward).
   */
  Roe<ByteVector> StoredAttachmentPlaintext(const std::vector<uint8_t>& content_hash);
  struct StoredAiImage {
    std::vector<uint8_t> content_hash;
    std::string view_path;
  };
  /** An image the user sends to the AI: private CAS + this thread's view file. Fails while locked. */
  Roe<StoredAiImage> StoreAiImage(const std::string& thread_id, const std::vector<uint8_t>& bytes,
                                  const std::string& mime);
  /** View file of a stored AI image, materialized from the CAS when missing; nullopt while locked or gone. */
  std::optional<std::string> AiImageViewPath(const std::string& thread_id, const std::vector<uint8_t>& content_hash,
                                             const std::string& mime);

  // --- Me → Storage ---------------------------------------------------------------------------
  /**
   * Manage storage: each `Async` runs on a worker and calls `done` on the UI thread; the one without blocks (a worker),
   * the delete calling `done` there. The attachments this device holds, one per (chat, hash); the bytes deleting `items`
   * would free; the delete itself (AttachmentFetchWorkflow::DeleteLocalAttachments).
   */
  std::vector<StoredAttachmentItem> ListStoredAttachments();
  void ListStoredAttachmentsAsync(std::function<void(std::vector<StoredAttachmentItem>)> done);
  uint64_t ReleasableAttachmentBytes(const std::vector<StoredAttachmentRef>& items);
  void ReleasableAttachmentBytesAsync(std::vector<StoredAttachmentRef> items, std::function<void(uint64_t)> done);
  void DeleteLocalAttachments(std::vector<StoredAttachmentRef> items,
                              std::function<void(StoredAttachmentDeleteResult)> done);
  void DeleteLocalAttachmentsAsync(std::vector<StoredAttachmentRef> items,
                                   std::function<void(StoredAttachmentDeleteResult)> done);
  /** A storage-grid cell's thumbnail, made on a background worker (returns at once; SetOnGridThumbnailReady). */
  void RequestGridThumbnail(const std::string& thread_id, const std::vector<uint8_t>& content_hash,
                            const std::string& mime, uint64_t page_generation);
  /** The page `page_generation` is left: its thumbnails not started yet are dropped. */
  void CancelGridThumbnails(uint64_t page_generation);
  /** The cell's thumbnail or video poster, when one exists (empty: none). A stat only. */
  std::string GridThumbnailPath(const std::string& thread_id, const std::vector<uint8_t>& content_hash);

  // --- Our files on the relay --------------------------------------------------------------------
  /** The relay files to offer deleting for a full files relay (the only quota this device can free). Blocks. */
  Roe<BlobQuotaRecoveryPlan> PlanRelayQuotaRecovery(const Error& quota_error);
  /**
   * What our messages on this device say of `blob_ids` (a plan's blob_ids_to_delete; empty: every file the relay lists) and
   * of what else is on our files relay, with the relay's own records and what `quota_error` needs (RelayFilesOfOurs). Asks
   * the relay for its list and reads every chat's messages: a worker.
   */
  Roe<RelayFilesOfOurs> OurRelayFiles(const std::vector<std::string>& blob_ids, const Error& quota_error);
  /** One file of a confirmed quota recovery (`/blob/delete`). Blocks. */
  Roe<void> DeleteRelayFileById(const std::string& blob_id);

  // --- What the pages hear (the UI thread; kept while closed) ------------------------------------
  /** An attachment arrived or went (or a chat made a thumbnail). */
  void SetOnStoredAttachmentsChanged(std::function<void()> callback);
  /** The thumbnail of a grid cell (RequestGridThumbnail) was made. */
  void SetOnGridThumbnailReady(
      std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash)> callback);
  /**
   * The chat: download percents moved and nothing else did (JobKeyFor key -> percent, -1 waiting), instead of the
   * messages-changed callback.
   */
  void SetOnAttachmentProgress(std::function<void(const std::map<std::string, int>& percents)> callback);
  /** The chat: a picture's preview was made (`made`) or cannot be made (its row is then a file card). */
  void SetOnChatPreviewDone(
      std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash, bool made)> callback);
  /** The level reached (80 / 90) when the server space is filling up. */
  void SetOnBlobSpaceWarning(std::function<void(int percent)> callback);

  // --- The owner's: need the key (delivery/hub/OwnerKey.h), so no page can call them ---------------------------------
  void SetPorts(const OwnerKey&, Ports ports) { ports_ = std::move(ports); }
  /** The profile opens: its folder, its content store (shared: a transfer may outlive a teardown) and its policy. */
  void Open(const OwnerKey&, const std::string& data_dir, const std::string& profile_id,
            std::shared_ptr<CasStore> content, const HubPolicyPrefs& policy);
  /**
   * Messaging was built, or its transports attached: the downloads and the inbox, the orchestrator, the peers' blob
   * transport and the vault know each other, and the reports go to the pages' callbacks. The owner's thread.
   */
  void Wire(const OwnerKey&);
  /** Asks for a file of ours (answered on the node upload lane) and offers for a file we asked about. */
  void BindAsks(const OwnerKey&);
  /** Whether a sender's app answers file asks (its account lists kDeviceFeatureFileAsk): FileAskStandingOf's input. */
  std::function<bool(const std::string& sender)> AskSenders(const OwnerKey&);
  void SetPolicy(const OwnerKey&, const HubPolicyPrefs& policy);
  /** The kind of network changed (the network monitor's thread; never Unknown). */
  void OnNetwork(const OwnerKey&, AutoDownloadNetwork network);
  /**
   * Shutdown's, before anything a transfer uses goes: the reports of this run end, what waits to download by itself is
   * dropped, and the transfers under way are aborted at their next progress tick and waited for.
   */
  void Stop(const OwnerKey&);
  /** The transfers alone (the owner's destructor). */
  void StopTransfers(const OwnerKey&);
  /** The transfers were told to stop (Stop, StopTransfers): one under way ends at its next progress tick. Any thread. */
  bool TransfersStopping(const OwnerKey&) const { return transfer_lane_.Stopping(); }
  /** Shutdown's, each where what it lets go of goes: the peers' transport, the node stores, the vault, the content. */
  void LetGoOfPeerClient(const OwnerKey&);
  void LetGoOfNodeStores(const OwnerKey&);
  void LetGoOfSecrets(const OwnerKey&);
  void LetGoOfContent(const OwnerKey&);
  /** Our uploaded copies of an attachment message, if any (DeleteRelayFileCopy, our node holds); a failure is logged. */
  void DeleteUploadedCopy(const OwnerKey&, const ThreadMessage& message);
  /** The download workflow, made when there is none yet. */
  AttachmentFetchWorkflow& Downloads(const OwnerKey&) { return Attachments(); }
  /** The same, null when none was made. */
  AttachmentFetchWorkflow* DownloadsIfAny(const OwnerKey&) { return downloads_.get(); }

private:
  struct AttachmentSendJob {
    std::string thread_id;
    ThreadKind kind = ThreadKind::Direct;
    std::shared_ptr<OutgoingAttachmentStore> store;
    std::string record_id;
    std::shared_ptr<const ByteVector> plaintext;
    ByteVector dek;
    int64_t started_ms = 0; // util::MonotonicNowMs: the transfer metric's duration
    uint64_t bytes = 0;
  };

  bool Initialized() const { return ports_.initialized && ports_.initialized(); }
  bool MessagingReady() const { return ports_.messaging_ready && ports_.messaging_ready(); }
  bool Stopping() const { return ports_.stopping && ports_.stopping(); }
  bool Mobile() const { return ports_.mobile && ports_.mobile(); }
  /** The profile's, behind Initialized(). */
  IThreadStore& Store() const { return *ports_.threads(); }
  IdentityStore& Identity() const { return *ports_.identity(); }
  ContactsStore* Contacts() const { return ports_.contacts ? ports_.contacts() : nullptr; }
  IdentityStore* IdentityPtr() const { return ports_.identity ? ports_.identity() : nullptr; }
  IGroupRosterStore* Rosters() const { return ports_.rosters ? ports_.rosters() : nullptr; }
  MeshDeliveryOrchestrator* Messaging() const { return ports_.messaging ? ports_.messaging() : nullptr; }
  InboxController* Inbox() const { return ports_.inbox ? ports_.inbox() : nullptr; }
  ProfileSecretsEngine* Secrets() const { return ports_.secrets ? ports_.secrets() : nullptr; }
  std::string OwnAccountId() const;
  /** The preferred relay's blob client now (none: not configured); a send holds its copy until it ends. */
  std::shared_ptr<IBlobClient> BlobClient() const;

  AttachmentFetchWorkflow& Attachments();
  /** Tells the downloads whether "download everything" applies on the current network (policy_ and the network). */
  void FeedAttachmentNetwork();
  void WireAttachmentDownloads();
  void BindFileAskFamilies();
  std::function<bool(const std::string& sender)> FileAskSenders();
  /** A file of ours sealed again from the content store (its own key and nonce) into a file of its own. */
  Roe<std::filesystem::path> ResealForFileAsk(const ContentRef& fields);
  void CheckBlobSpace(bool after_quota_error);
  Roe<Thread> AttachmentTargetThread(const std::string& thread_id);
  /**
   * A staged file's send to `thread` follows the sender's rule (projects/file-delivery): its readers' cards and our
   * node relays give the plan; a node copy goes to the holder's store, beside the HTTPS upload (`large`: on the node
   * upload lane, else on a worker).
   */
  void SetFileCopies(ChatAttachmentUploadOptions& options, const Thread& thread, bool large);
  /** The store of our node relay `relay_id` for our account; null when it cannot be reached now. Any thread. */
  std::shared_ptr<content::NodeRelayStore> OurNodeStore(const RelayId& relay_id);
  void ResumeAttachmentNow(const std::string& thread_id, const std::string& record_id,
                           std::function<void(Roe<ThreadMessage>)> on_done,
                           std::function<bool(uint64_t done, uint64_t total)> progress,
                           std::shared_ptr<const std::atomic<bool>> cancelled);
  std::function<bool(uint64_t done, uint64_t total)> LaneAwareProgress(
      std::function<bool(uint64_t done, uint64_t total)> progress);
  void FinishAttachmentSend(const std::shared_ptr<AttachmentSendJob>& job, Roe<ContentRef> fields,
                            const std::function<void(Roe<ThreadMessage>)>& finish);
  /** The attachment fields of a message (by id: one row); none: not an attachment, or no profile open. */
  std::optional<ContentRef> FieldsOfMessage(const std::string& thread_id, const std::string& message_id);

  RelayAccess& relays_;
  OwnAccount& own_account_;
  SystemControlRegistry& system_controls_;
  Ports ports_;
  /** The profile's (Open); kept until the next one. */
  std::string data_dir_;
  std::string profile_id_;
  HubPolicyPrefs policy_;
  /** This part's share of the profile's content store; dropped at Shutdown (LetGoOfContent). */
  std::shared_ptr<CasStore> content_;
  std::unique_ptr<AttachmentSuppressionStore> suppressions_;
  std::unique_ptr<AttachmentFetchWorkflow> downloads_;
  /** The last known kind of network for automatic downloads (written on the network monitor's thread). */
  std::atomic<AutoDownloadNetwork> attachment_network_{AutoDownloadNetwork::Unknown};
  /** The 15 s "no network report yet" timer is pending (at most one). */
  std::atomic<bool> attachment_network_timer_armed_{false};
  /** Guards that timer and its UI post: invalidated at Stop and when this goes. */
  pp::Lifetime attachment_network_lifetime_;
  AttachmentSendLimiter attachment_send_limiter_;
  /** Server-space warnings: once per level and run, and at most one list call a day. */
  BlobSpaceMonitor blob_space_monitor_;
  std::mutex blob_space_mutex_;
  std::function<void(int percent)> on_blob_space_warning_;
  /** The pages' callbacks: set on the UI thread, read (copied under the lock) where a change is reported. */
  std::mutex storage_callbacks_mu_;
  std::function<void()> on_stored_attachments_changed_;
  std::atomic<bool> change_pending_{false};
  std::function<void(const std::map<std::string, int>& percents)> on_attachment_progress_;
  std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash)> on_grid_thumbnail_ready_;
  std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash, bool made)>
      on_chat_preview_done_;
  /** Guards the workflow's change reports and their UI posts: invalidated at Stop and when this goes. */
  pp::Lifetime storage_callbacks_lifetime_;
  /** The answers to file asks about our files (BindFileAskFamilies). */
  std::shared_ptr<FileAskAnswerer> file_ask_answerer_;
  /**
   * Where large attachment transfers run (see LargeTransferLane): one upload thread and one download thread, one job at a
   * time each. Declared last so it is destroyed first, and stopped and joined in Stop() before anything a job uses goes.
   */
  LargeTransferLane transfer_lane_;
};

} // namespace pp::messaging
