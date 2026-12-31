#include "messaging/hub/ChatFiles.h"

#include "account/hub/OwnAccount.h"
#include "content/AttachmentContentCipher.h"
#include "content/AttachmentMetrics.h"
#include "content/NodeRelayStore.h"
#include "content/RelayFileTransfer.h"
#include "conversation/types/IGroupRosterStore.h"
#include "conversation/types/IThreadStore.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/hub/OwnerKey.h"
#include "delivery/hub/RelayAccess.h"
#include "delivery/types/MessagingLimits.h"
#include "delivery/types/SendRelayOptions.h"
#include "messaging/AttachmentCache.h"
#include "messaging/ReadableFiles.h"
#include "messaging/FileAsk.h"
#include "messaging/TransferWait.h"
#include "messaging/attachments/AttachmentContent.h"
#include "messaging/attachments/AttachmentFetch.h"
#include "messaging/attachments/FileAskAnswerer.h"
#include "messaging/attachments/FileOffers.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "messaging/voice/AudioContainerSniff.h"
#include "core/base/PathUtf8.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/error/AppError.h"
#include "core/people/ContactsStore.h"
#include "core/people/DeviceFeatures.h"
#include "core/people/IdentityStore.h"
#include "core/types/Localized.h"
#include "common/Utilities.h"
#include "common/runtime/AppRuntime.h"

#include <chrono>
#include <fstream>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

/** The sender-side "too big" error: names the limit, in the words people read. */
Error AttachmentTooLargeError(const uint64_t max_bytes) {
  return AppError::Blob(Err::Blob::TooLarge, "Attachment over the size limit")
      .WithUser(Localized("chat.attachment.too_large", {{"limit", FormatAttachmentLimit(max_bytes)}}));
}

} // namespace

ChatFiles::ChatFiles(RelayAccess& relays, OwnAccount& own_account, SystemControlRegistry& system_controls)
    : relays_(relays), own_account_(own_account), system_controls_(system_controls) {
  redirectLogger("ChatFiles");
}

ChatFiles::~ChatFiles() = default;

// --- The owner's -------------------------------------------------------------------------------

void ChatFiles::Open(const OwnerKey&, const std::string& data_dir, const std::string& profile_id,
                     std::shared_ptr<CasStore> content, const HubPolicyPrefs& policy) {
  // The last Stop stopped the transfers' lane, which every upload and download asks whether to go on.
  transfer_lane_.Reopen();
  data_dir_ = data_dir;
  profile_id_ = profile_id;
  content_ = std::move(content);
  policy_ = policy;
}

void ChatFiles::Wire(const OwnerKey&) {
  WireAttachmentDownloads();
}

void ChatFiles::BindAsks(const OwnerKey&) {
  BindFileAskFamilies();
}

std::function<bool(const std::string&)> ChatFiles::AskSenders(const OwnerKey&) {
  return FileAskSenders();
}

void ChatFiles::SetPolicy(const OwnerKey&, const HubPolicyPrefs& policy) {
  policy_ = policy;
  if (downloads_) {
    downloads_->SetDownloadPolicy(EffectiveAttachmentDownloadPolicy(
        policy.attachment_download_policy, policy.attachment_auto_on_wifi, policy.attachment_auto_on_cellular));
    FeedAttachmentNetwork();
  }
}

void ChatFiles::OnNetwork(const OwnerKey&, const AutoDownloadNetwork network) {
  attachment_network_.store(network);
  AppRuntime::PostUI([this]() { FeedAttachmentNetwork(); }); // where the policy is applied
}

void ChatFiles::Stop(const OwnerKey&) {
  // The unknown-network timer (and its UI post) of this run never reach this again; a later run arms its own.
  attachment_network_lifetime_.InvalidateAndWait();
  attachment_network_timer_armed_.store(false);
  storage_callbacks_lifetime_.InvalidateAndWait(); // the attachment change reports of this run (rewired at Wire)
  if (downloads_) {
    // The workflow outlives the run (rewired at the next Wire) and is let go by the secrets before their ClearDek: its
    // wake stops here and the downloads queued by themselves go (a tapped or running one goes on as before).
    downloads_->CancelAutomaticDownloads();
  }
  transfer_lane_.Shutdown(); // aborts a transfer at its next progress tick and joins the lane's threads
}

void ChatFiles::StopTransfers(const OwnerKey&) {
  transfer_lane_.Shutdown();
}

void ChatFiles::LetGoOfPeerClient(const OwnerKey&) {
  if (downloads_) {
    downloads_->SetPeerClient({});
  }
}

void ChatFiles::LetGoOfNodeStores(const OwnerKey&) {
  if (downloads_) {
    downloads_->SetNodeStores({});
  }
}

void ChatFiles::LetGoOfSecrets(const OwnerKey&) {
  if (downloads_ && Secrets() != nullptr) {
    Secrets()->UnregisterDekConsumer(downloads_.get());
  }
}

void ChatFiles::LetGoOfContent(const OwnerKey&) {
  if (downloads_) {
    downloads_->SetContent(nullptr); // a worker still running keeps its own reference
  }
  content_.reset();
}

std::string ChatFiles::OwnAccountId() const {
  auto identity = IdentityPtr() ? IdentityPtr()->Get() : Roe<LocalIdentity>(Error("no identity"));
  return identity ? identity->account_id : std::string();
}

std::shared_ptr<IBlobClient> ChatFiles::BlobClient() const {
  return relays_.BlobClient(kOwner);
}

// --- Its work ----------------------------------------------------------------------------------

void ChatFiles::SetOnStoredAttachmentsChanged(std::function<void()> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_stored_attachments_changed_ = std::move(callback);
}

void ChatFiles::SetOnGridThumbnailReady(
    std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash)> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_grid_thumbnail_ready_ = std::move(callback);
}

void ChatFiles::SetOnAttachmentProgress(std::function<void(const std::map<std::string, int>& percents)> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_attachment_progress_ = std::move(callback);
}

int ChatFiles::AttachmentProgressForKey(const std::string& key) const {
  return downloads_ ? downloads_->ProgressPercentForKey(key) : -1;
}

void ChatFiles::SetOnChatPreviewDone(
    std::function<void(const std::string& thread_id, const std::vector<uint8_t>& content_hash, bool made)> callback) {
  std::lock_guard lock(storage_callbacks_mu_);
  on_chat_preview_done_ = std::move(callback);
}

Roe<BlobQuotaRecoveryPlan> ChatFiles::PlanRelayQuotaRecovery(const Error& quota_error) {
  if (!Initialized()) {
    return Error("Messaging hub not initialized");
  }
  if (!MessagingReady()) {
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

void ChatFiles::DeleteUploadedCopy(const OwnerKey&, const ThreadMessage& message) {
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

Roe<RelayFilesOfOurs> ChatFiles::OurRelayFiles(const std::vector<std::string>& blob_ids, const Error& quota_error) {
  if (!Initialized()) {
    return Error("Messaging hub not initialized");
  }
  const std::shared_ptr<IBlobClient> blob = BlobClient();
  const std::string account = OwnAccountId();
  if (!blob || account.empty()) {
    return Error("Blob client not configured");
  }
  // Read beside the client the list is asked of: another relay may be preferred by the time it answers.
  const std::string relay_base = relays_.Registration(kOwner)->BaseUrl();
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
  asked.holds = [content = content_](const std::vector<uint8_t>& content_hash) {
    return content && AttachmentLocalBytes(*content, content_hash) > 0;
  };
  asked.speaks_for = [this](const std::string& device) { return own_account_.SpeaksFor(device); };
  return AttachmentFetchWorkflow::OurRelayFiles(Store(), asked, util::NowUnixMs());
}

Roe<void> ChatFiles::DeleteRelayFileById(const std::string& blob_id) {
  if (!Initialized()) {
    return Error("Messaging hub not initialized");
  }
  if (!MessagingReady()) {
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

AttachmentLimits ChatFiles::CurrentAttachmentLimits() const {
  return DefaultAttachmentLimits();
}

void ChatFiles::SetOnBlobSpaceWarning(std::function<void(int percent)> callback) {
  std::lock_guard lock(blob_space_mutex_);
  on_blob_space_warning_ = std::move(callback);
}

void ChatFiles::CheckBlobSpace(const bool after_quota_error) {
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

Roe<Thread> ChatFiles::AttachmentTargetThread(const std::string& thread_id) {
  if (!Initialized()) {
    return Error("Messaging hub not initialized");
  }
  if (!MessagingReady()) {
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

std::shared_ptr<NodeRelayStore> ChatFiles::OurNodeStore(const RelayId& relay_id) {
  auto reach = relays_.NodeRelays().StoreReachOf(kOwner, relay_id);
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

void ChatFiles::SetFileCopies(ChatAttachmentUploadOptions& options, const Thread& thread, const bool large) {
  // Who reads the file: the 1:1 peer, or the group's other members, as the roster has them now.
  std::vector<std::string> readers;
  const std::string own = OwnAccountId();
  if (thread.kind == ThreadKind::Direct) {
    if (thread.peer_identity_kind == "account" && !thread.peer_identity_value.empty()) {
      readers.push_back(thread.peer_identity_value);
    }
  } else if (thread.kind == ThreadKind::Group && thread.group_id && Rosters() != nullptr) {
    auto members = Rosters()->ListMembers(*thread.group_id);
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
    if (!Messaging() || Stopping()) {
      return FileSendPlan{};
    }
    RecipientRelays& cards = Messaging()->Delivery().Recipients();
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

void ChatFiles::SendAttachmentAsync(const std::string& thread_id, OutgoingAttachment attachment,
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
  upload_opts.peer_client = Messaging() ? Messaging()->PeerBlobClient() : nullptr;
  upload_opts.contacts = Contacts();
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

void ChatFiles::ResumeAttachmentAsync(const std::string& thread_id, const std::string& record_id,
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

void ChatFiles::ResumeAttachmentNow(const std::string& thread_id, const std::string& record_id,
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
  upload_opts.peer_client = Messaging() ? Messaging()->PeerBlobClient() : nullptr;
  upload_opts.contacts = Contacts();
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

std::function<bool(uint64_t done, uint64_t total)> ChatFiles::LaneAwareProgress(
    std::function<bool(uint64_t done, uint64_t total)> progress) {
  // Shutdown aborts a transfer in flight at its next progress tick.
  return [this, progress = std::move(progress)](const uint64_t done, const uint64_t total) {
    if (transfer_lane_.Stopping()) {
      return false;
    }
    return progress ? progress(done, total) : true;
  };
}

std::vector<OutgoingAttachmentRecord> ChatFiles::PendingOutgoingAttachments(const std::string& thread_id) {
  const ByteVector dek = Attachments().CopyDek();
  if (dek.empty() || profile_id_.empty() || data_dir_.empty()) {
    return {};
  }
  return OutgoingAttachmentStore(data_dir_, profile_id_).ListForThread(thread_id, dek);
}

std::optional<std::vector<OutgoingAttachmentRecord>> ChatFiles::PendingOutgoingAttachmentsChecked(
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

void ChatFiles::DiscardOutgoingAttachment(const std::string& record_id) {
  OutgoingAttachmentStore(data_dir_, profile_id_).Remove(record_id);
}

void ChatFiles::CleanStaleAttachmentFiles() {
  if (data_dir_.empty()) {
    return;
  }
  OutgoingAttachmentStore(data_dir_, profile_id_).CleanupStale(OutgoingAttachmentStore::kMaxAgeMs);
  CleanIncomingCiphertext(data_dir_);                                       // a download that never finished
  (void)RemoveReadableFiles({std::filesystem::path(data_dir_) / "picked"}); // copies of content:// picks
  (void)WipeAllAttachmentViewCaches(data_dir_); // plaintext views live for a session only: none from the last one
}

void ChatFiles::FinishAttachmentSend(const std::shared_ptr<AttachmentSendJob>& job, Roe<ContentRef> fields,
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
    if (downloads_) {
      downloads_->EnqueueFromMessage(job->thread_id, sent);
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
  auto sent = job->kind == ThreadKind::Group ? Messaging()->SendGroupMessage(job->thread_id, display, opts)
                                             : Messaging()->SendUserMessage(job->thread_id, display, opts);
  if (sent) {
    keep_sent_copy(*sent);
  }
  Attachments().ReleaseBytesForSend(fields->content_hash);
  EmitAttachmentTransferMetric("send", job->bytes, elapsed(), static_cast<bool>(sent));
  finish(std::move(sent));
}

AttachmentFetchWorkflow& ChatFiles::Attachments() {
  if (!downloads_) {
    downloads_ = std::make_unique<AttachmentFetchWorkflow>();
    downloads_->SetProfileDataDir(data_dir_);
    downloads_->SetContent(content_);
    downloads_->SetLimits(CurrentAttachmentLimits());
  }
  return *downloads_;
}

void ChatFiles::FeedAttachmentNetwork() {
  if (!downloads_) {
    return;
  }
  // A desktop is always on Wi-Fi; a phone waits for its first network report (until then large files stay queued).
  const AutoDownloadNetwork network =
      Mobile() ? attachment_network_.load() : AutoDownloadNetworkOf(NetworkState{}, /*mobile_host=*/false);
  if (network == AutoDownloadNetwork::Unknown) {
    return;
  }
  downloads_->SetAutoAllowedOnNetwork(
      AutoDownloadAllowedOn(network, policy_.attachment_auto_on_wifi, policy_.attachment_auto_on_cellular));
}

void ChatFiles::WireAttachmentDownloads() {
  if (!suppressions_) {
    suppressions_ = std::make_unique<AttachmentSuppressionStore>(data_dir_);
  } else {
    suppressions_->SetProfileDir(data_dir_);
  }
  if (!downloads_) {
    downloads_ = std::make_unique<AttachmentFetchWorkflow>();
  }
  downloads_->SetProfileDataDir(data_dir_);
  downloads_->SetContent(content_);
  downloads_->SetLimits(CurrentAttachmentLimits());
  downloads_->SetTransferLane(&transfer_lane_);
  // Automatic downloads wait while a call or a live session is on (TC010); the owner outlives the hub.
  downloads_->SetBackgroundHold([wait = ports_.transfer_wait ? ports_.transfer_wait() : nullptr] {
    return wait && wait->AutomaticDownloadsWait();
  });
  downloads_->SetFetchDependencies(&Store(), Contacts(), IdentityPtr(),
                                   Messaging() ? Messaging()->PeerBlobClient() : nullptr);
  downloads_->SetSuppressionStore(suppressions_.get());
  // A version 2 file's holders: read as our account from our own node relays (projects/file-delivery).
  downloads_->SetNodeStores([this](const RelayId& relay_id) { return OurNodeStore(relay_id); });
  downloads_->SetDownloadPolicy(EffectiveAttachmentDownloadPolicy(
      policy_.attachment_download_policy, policy_.attachment_auto_on_wifi, policy_.attachment_auto_on_cellular));
  FeedAttachmentNetwork();
  if (Mobile() && attachment_network_.load() == AutoDownloadNetwork::Unknown &&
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
  downloads_->SetOnChanged(storage_callbacks_lifetime_.Bind([this](const AttachmentFetchWorkflow::Change& change) {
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
    change_pending_.store(true);
    if (Messaging()) {
      Messaging()->NotifyMessagesChanged();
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
  downloads_->FileOffers().SetOnAskChanged(storage_callbacks_lifetime_.Bind([this](const AskedMessage&) {
    change_pending_.store(true);
    if (Messaging()) {
      Messaging()->NotifyMessagesChanged();
    }
  }));
  // A grid cell's thumbnail: only that cell is refreshed (no chat re-render, no recount of the storage lists).
  downloads_->SetOnGridThumbnailReady(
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
  downloads_->SetOnChatPreviewDone(storage_callbacks_lifetime_.Bind(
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
  if (Inbox()) {
    Inbox()->SetProfileDataDir(data_dir_);
    Inbox()->SetAttachmentDownloads(downloads_.get());
  }
  if (Messaging()) {
    Messaging()->SetAttachmentDownloads(downloads_.get());
    if (const auto peer_blob = Messaging()->PeerBlobService()) {
      // The receiver's own pace and disk limits apply to what a contact pushes straight to this device too.
      peer_blob->SetPushGate([workflow = downloads_.get()](const std::string& sender, const uint64_t bytes) {
        return workflow->TryAcceptDirectPush(sender, bytes);
      });
      if (Secrets() != nullptr) {
        Secrets()->RegisterDekConsumer(peer_blob.get());
        if (Secrets()->IsUnlocked()) {
          (void)Secrets()->RedistributeUnlockedDek();
        }
      }
    }
  }
  if (Secrets() != nullptr) {
    Secrets()->RegisterDekConsumer(downloads_.get());
    if (Secrets()->IsUnlocked()) {
      (void)Secrets()->RedistributeUnlockedDek();
    }
  }
}

void ChatFiles::RequestAttachmentDownload(const std::string& thread_id, const std::string& message_id) {
  if (!Initialized() || thread_id.empty() || message_id.empty()) {
    return;
  }
  Attachments().RequestDownload(thread_id, message_id, Store());
}

void ChatFiles::CancelAttachmentDownload(const std::string& thread_id, const std::string& message_id) {
  if (!Initialized() || thread_id.empty() || message_id.empty()) {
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

std::vector<StoredAttachmentItem> ChatFiles::ListStoredAttachments() {
  if (!Initialized()) {
    return {};
  }
  return Attachments().ListStoredAttachments(Store());
}

uint64_t ChatFiles::ReleasableAttachmentBytes(const std::vector<StoredAttachmentRef>& items) {
  if (!Initialized()) {
    return 0;
  }
  return Attachments().ReleasableBytes(Store(), items);
}

void ChatFiles::DeleteLocalAttachments(std::vector<StoredAttachmentRef> items,
                                       std::function<void(StoredAttachmentDeleteResult)> done) {
  if (!Initialized()) {
    if (done) {
      done(StoredAttachmentDeleteResult{});
    }
    return;
  }
  Attachments().DeleteLocalAttachments(Store(), std::move(items), std::move(done));
}

void ChatFiles::RequestGridThumbnail(const std::string& thread_id, const std::vector<uint8_t>& content_hash,
                                     const std::string& mime, const uint64_t page_generation) {
  if (!Initialized()) {
    return;
  }
  Attachments().RequestGridThumbnail(thread_id, content_hash, mime, page_generation);
}

void ChatFiles::CancelGridThumbnails(const uint64_t page_generation) {
  if (downloads_) {
    downloads_->CancelGridThumbnails(page_generation);
  }
}

void ChatFiles::CancelChatPreviews() {
  if (downloads_) {
    downloads_->CancelChatPreviews();
  }
}

std::string ChatFiles::GridThumbnailPath(const std::string& thread_id, const std::vector<uint8_t>& content_hash) {
  if (!Initialized()) {
    return {};
  }
  return Attachments().GridThumbnailPath(thread_id, content_hash);
}

void ChatFiles::BindFileAskFamilies() {
  file_ask_answerer_ = std::make_shared<FileAskAnswerer>(FileAskAnswerPorts{
      .answers = [this](const std::string& to_device) { return own_account_.SpeaksFor(to_device); },
      .asked_reference = [this](const FileAsk& ask, const std::string& asker) -> std::optional<ContentRef> {
        return Messaging() ? Messaging()->AskedFileReference(ask, asker) : std::nullopt;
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
        if (!Messaging() || Stopping()) {
          return Error("Messaging stopped");
        }
        return Messaging()->Delivery().Lane().Send(asker, *notice);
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
    if (!downloads_) {
      return;
    }
    std::optional<AskedMessage> asked = Attachments().FileOffers().Take(offer, util::NowUnixMs());
    const bool placed = offer.result == FileOfferResult::Node || offer.result == FileOfferResult::Url;
    if (!asked || !placed || !AppRuntime::IsRunning()) {
      return;
    }
    AppRuntime::PostWorkerNormal([this, asked = std::move(*asked)]() {
      if (downloads_ && Initialized()) {
        Attachments().RetryDownload(asked.thread_id, asked.message_id, Store());
      }
    });
  }));
}

Roe<std::filesystem::path> ChatFiles::ResealForFileAsk(const ContentRef& fields) {
  const std::shared_ptr<CasStore> content = content_;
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

Roe<void> ChatFiles::AskForFile(const std::string& thread_id, const std::string& message_id) {
  if (!Initialized() || !Messaging() || !downloads_) {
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
  auto self = Messaging()->OwnAccountCards().DevicePeerId();
  if (!self) {
    return self.error();
  }
  // The device that sent it answers; a message without it is answered by the sender's main device.
  std::optional<std::string> to_device = row.sender_device;
  if (!to_device) {
    to_device = Messaging()->MainDeviceOf(sender);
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
  if (auto sent = Messaging()->Delivery().Lane().Send(sender, *notice, false, true); !sent) {
    return sent.error();
  }
  offers.NoteAsked(file, AskedMessage{.thread_id = thread_id, .message_id = message_id}, now_ms);
  return {};
}

std::optional<FileOffer> ChatFiles::FileAskRefusal(const std::string& thread_id, const std::string& message_id) {
  if (!Initialized() || !downloads_) {
    return std::nullopt;
  }
  auto message = Store().GetMessage(thread_id, message_id);
  if (!message || !*message) {
    return std::nullopt;
  }
  return FileAskStandingOf(Attachments().FileOffers(), **message, FileAskSenders(), util::NowUnixMs()).refusal;
}

std::function<bool(const std::string&)> ChatFiles::FileAskSenders() {
  return [this](const std::string& sender) {
    return Messaging() && Messaging()->Delivery().Recipients().HasFeatures(sender, kDeviceFeatureFileAsk);
  };
}

void ChatFiles::ListStoredAttachmentsAsync(std::function<void(std::vector<StoredAttachmentItem>)> done) {
  AppRuntime::PostWorkerAndReplyOnUI<std::vector<StoredAttachmentItem>>(
      WorkerLane::Normal,
      [this]() -> std::vector<StoredAttachmentItem> {
        if (AppRuntime::IsShuttingDown() || !Initialized()) {
          return {};
        }
        return ListStoredAttachments();
      },
      [done = std::move(done)](std::vector<StoredAttachmentItem> items) {
        if (done) {
          done(std::move(items));
        }
      });
}

void ChatFiles::ReleasableAttachmentBytesAsync(std::vector<StoredAttachmentRef> items,
                                               std::function<void(uint64_t)> done) {
  AppRuntime::PostWorkerAndReplyOnUI<uint64_t>(
      WorkerLane::Normal,
      [this, items = std::move(items)]() -> uint64_t {
        if (AppRuntime::IsShuttingDown() || !Initialized()) {
          return 0;
        }
        return ReleasableAttachmentBytes(items);
      },
      [done = std::move(done)](const uint64_t bytes) {
        if (done) {
          done(bytes);
        }
      });
}

void ChatFiles::DeleteLocalAttachmentsAsync(std::vector<StoredAttachmentRef> items,
                                            std::function<void(StoredAttachmentDeleteResult)> done) {
  AppRuntime::PostWorkerAndReplyOnUI<StoredAttachmentDeleteResult>(
      WorkerLane::Normal,
      [this, items = std::move(items)]() mutable -> StoredAttachmentDeleteResult {
        StoredAttachmentDeleteResult result;
        if (AppRuntime::IsShuttingDown() || !Initialized()) {
          return result;
        }
        DeleteLocalAttachments(std::move(items), [&result](StoredAttachmentDeleteResult done_result) {
          result = done_result; // called on this worker before DeleteLocalAttachments returns
        });
        return result;
      },
      [done = std::move(done)](StoredAttachmentDeleteResult result) {
        if (done) {
          done(result);
        }
      });
}

void ChatFiles::EnsureThreadAttachments(const std::string& thread_id) {
  if (Initialized()) {
    Attachments().EnsureThreadQueued(thread_id, Store());
  }
}

void ChatFiles::RetryAttachmentDownload(const std::string& thread_id, const std::string& message_id) {
  if (Initialized()) {
    Attachments().RetryDownload(thread_id, message_id, Store());
  }
}

std::optional<ChatFiles::AttachmentInfo> ChatFiles::AttachmentInfoForMessage(const std::string& thread_id,
                                                                             const std::string& message_id) {
  if (auto fields = FieldsOfMessage(thread_id, message_id)) {
    return AttachmentInfo{.mime = fields->mime, .byte_length = fields->byte_length};
  }
  return std::nullopt;
}

std::optional<std::string> ChatFiles::AttachmentLocalPathForMessage(const std::string& thread_id,
                                                                    const std::string& message_id, bool* made_view) {
  if (made_view) {
    *made_view = false;
  }
  auto fields = FieldsOfMessage(thread_id, message_id);
  if (!fields) {
    return std::nullopt;
  }
  // A view made earlier this session is just used (no work, no metric line).
  if (const std::string existing =
          AttachmentLocalPath(data_dir_, thread_id, fields->content_hash, fields->mime, fields->filename);
      !existing.empty()) {
    return existing;
  }
  // Opening decrypts the stored copy into the session view: its time, memory and failure are measured.
  const int64_t open_started_ms = util::MonotonicNowMs();
  auto view = Attachments().EnsureLocalViewPath(thread_id, fields->content_hash, fields->mime, fields->filename);
  const bool ok = view && !view->empty();
  EmitAttachmentTransferMetric("open", fields->byte_length, util::MonotonicNowMs() - open_started_ms, ok);
  if (!ok) {
    return std::nullopt;
  }
  if (made_view) {
    *made_view = true;
  }
  if (fields->byte_length > kMaxDirectAttachmentBytes) {
    Attachments().MaybeBuildPoster(thread_id, *fields, /*after_open=*/true); // a large video's first poster
  }
  return *view;
}

uint64_t ChatFiles::AttachmentStoredBytes(const std::vector<uint8_t>& content_hash) {
  const std::shared_ptr<CasStore> content = content_;
  return content ? AttachmentLocalBytes(*content, content_hash) : 0;
}

Roe<ByteVector> ChatFiles::StoredAttachmentPlaintext(const std::vector<uint8_t>& content_hash) {
  const std::shared_ptr<CasStore> content = content_;
  if (!content) {
    return Error("No content store");
  }
  const ByteVector dek = Attachments().CopyDek();
  if (dek.empty()) {
    return Error("The profile is locked");
  }
  return LoadAttachmentPlaintext(*content, content_hash, dek);
}

std::optional<std::string> ChatFiles::AttachmentOpenPathForMessage(const std::string& thread_id,
                                                                   const std::string& message_id, bool* made_view) {
  auto view = AttachmentLocalPathForMessage(thread_id, message_id, made_view);
  auto fields = view ? FieldsOfMessage(thread_id, message_id) : std::nullopt;
  if (!fields) {
    return view;
  }
  // A sound file's name may not say what it is (an MPEG-4 file named .mp3): the link gets the real extension.
  std::string content_ext;
  if (fields->mime.rfind("audio/", 0) == 0) {
    if (const char* ext = AudioContainerExtension(SniffAudioFile(PathFromUtf8(*view)))) {
      content_ext = ext;
    }
  }
  return AttachmentNamedOpenPath(data_dir_, thread_id, fields->content_hash, fields->mime, fields->filename, *view,
                                 content_ext);
}

Roe<ChatFiles::StoredAiImage> ChatFiles::StoreAiImage(const std::string& thread_id, const std::vector<uint8_t>& bytes,
                                                      const std::string& mime) {
  if (!Initialized()) {
    return Error("Messaging hub not initialized");
  }
  auto stored = Attachments().StoreLocalImage(thread_id, bytes, mime);
  if (!stored) {
    return stored.error();
  }
  return StoredAiImage{.content_hash = std::move(stored->content_hash), .view_path = std::move(stored->view_path)};
}

std::optional<std::string> ChatFiles::AiImageViewPath(const std::string& thread_id,
                                                      const std::vector<uint8_t>& content_hash,
                                                      const std::string& mime) {
  if (!Initialized()) {
    return std::nullopt;
  }
  auto view = Attachments().EnsureLocalViewPath(thread_id, content_hash, mime, std::string());
  if (!view || view->empty()) {
    return std::nullopt;
  }
  return *view;
}

bool ChatFiles::AttachmentOpenNeedsConfirmForMessage(const std::string& thread_id, const std::string& message_id) {
  const auto fields = FieldsOfMessage(thread_id, message_id);
  if (!fields) {
    return true;
  }
  const std::string path =
      AttachmentLocalPath(data_dir_, thread_id, fields->content_hash, fields->mime, fields->filename);
  return !AttachmentSafeToAutoOpen(path, fields->mime);
}

std::optional<ContentRef> ChatFiles::FieldsOfMessage(const std::string& thread_id, const std::string& message_id) {
  if (!Initialized()) {
    return std::nullopt;
  }
  auto found = Store().GetMessage(thread_id, message_id); // by id: one row, not a 10000-row scan
  if (!found || !found->has_value() || (*found)->content_type != ChatContentType::Attachment) {
    return std::nullopt;
  }
  if (auto fields = ChatPayloadCodec::DecodeAttachmentJson((*found)->payload_json)) {
    return std::move(*fields);
  }
  return std::nullopt;
}
} // namespace pp::messaging
