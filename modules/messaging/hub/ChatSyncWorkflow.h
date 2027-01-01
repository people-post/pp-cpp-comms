#pragma once

#include "delivery/RelayClients.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/IdentityStore.h"
#include "messaging/RelayReceivePipeline.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "messaging/types/Names.h"

namespace pp::delivery {
class IChatHistoryPeerClient;
} // namespace pp::delivery

namespace pp::messaging {

class InboxController;
class AttachmentFetchWorkflow;

struct ChatSyncResult {
  size_t ingested = 0;
  bool empty_gap_closed = false;
};

/** Unified E2E backfill — peer-direct, then relay. */
class ChatSyncWorkflow {
public:
  ChatSyncWorkflow(IThreadStore& store, IdentityStore& identity, std::shared_ptr<IRelayClient> relay,
                   RelayReceivePipeline& receive_pipeline, InboxController& inbox,
                   std::weak_ptr<IChatHistoryPeerClient> peer_client = {});

  Roe<ChatSyncResult> FetchChatTargetMessages(const std::string& thread_id, ChatHistoryRequest request);
  void FetchChatTargetMessagesAsync(const std::string& thread_id, ChatHistoryRequest request,
                                    std::function<void(Roe<ChatSyncResult>)> on_done);
  /** The known gap, then what follows the newest message held: in a private chat only once nothing before is missing. */
  Roe<ChatSyncResult> TailSync(const std::string& thread_id);
  void TailSyncAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  Roe<ChatSyncResult> RepairGap(const std::string& thread_id, uint64_t gap_min, uint64_t gap_max);
  void RepairGapAsync(const std::string& thread_id, uint64_t gap_min, uint64_t gap_max,
                      std::function<void(Roe<ChatSyncResult>)> on_done);
  /** TailSync, then one older-history page when applicable. */
  Roe<ChatSyncResult> UserInitiatedSync(const std::string& thread_id);
  void UserInitiatedSyncAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  /** Gap banner: repair known gap range only (not unsent outbox). */
  Roe<ChatSyncResult> RetryGapSync(const std::string& thread_id);
  void RetryGapSyncAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  /** Scroll-triggered older history page. */
  Roe<ChatSyncResult> ScrollBackfill(const std::string& thread_id);
  void ScrollBackfillAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);

  void SetOnMessagesChanged(std::function<void()> callback);
  void SetAttachmentDownloads(AttachmentFetchWorkflow* downloads);
  /**
   * Where stream history is asked from now on (the relay that holds it; it follows My relays). A sync in flight
   * finishes on the relay it started with. Any thread.
   */
  void SetHistoryRelay(std::shared_ptr<IRelayClient> relay);
  /**
   * The peer-direct history client (none: relay only), kept weakly: a sync locks it when it begins and holds it to its
   * end, so its owner can let it go at any time. Any thread.
   */
  void SetPeerHistoryClient(std::weak_ptr<IChatHistoryPeerClient> peer_client);

private:
  /** One answer taken: what it brought, and whether the answerer has more. */
  struct SyncPage {
    ChatSyncResult result;
    bool has_more = false;
  };
  void FetchPageAsync(const std::string& thread_id, ChatHistoryRequest request,
                      std::function<void(Roe<SyncPage>)> on_done);
  /**
   * Page after page up from the request's lower bound, while each moves the contiguous run (chat_sync::NextPageMin), at
   * most kMaxSyncPages. `pages` and `taken`: what this sync did so far.
   */
  void FetchUpAsync(const std::string& thread_id, ChatHistoryRequest request,
                    std::function<void(Roe<ChatSyncResult>)> on_done, size_t pages = 0, ChatSyncResult taken = {});
  Roe<ChatSyncResult> RepairKnownGap(const std::string& thread_id);
  void RepairKnownGapAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  void FollowNewestAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done,
                         ChatSyncResult taken);
  void MergeSyncResult(ChatSyncResult& aggregate, const ChatSyncResult& partial) const;
  void AdvanceContiguousThroughStoredSeqs(const std::string& thread_id, uint32_t session_epoch);
  Roe<ChatHistoryRequest> BuildRequest(const Thread& thread, uint32_t session_epoch, uint64_t history_floor_seq,
                                       std::optional<uint64_t> min_sender_seq, std::optional<uint64_t> max_sender_seq,
                                       size_t limit, const std::string& order) const;
  Roe<ChatSyncResult> IngestHistoryResponse(const std::string& thread_id, const ChatHistoryRequest& request,
                                            ChatHistoryResponse response,
                                            MessageTransport transport = MessageTransport::Relay);
  bool PassesEmptyGapGuard(const std::string& thread_id, uint32_t session_epoch, const std::string& seq_owner,
                           uint64_t gap_max) const;
  std::shared_ptr<IRelayClient> HistoryRelay() const;
  std::shared_ptr<IChatHistoryPeerClient> PeerHistoryClient() const;

  IThreadStore& store_;
  IdentityStore& identity_;
  mutable std::mutex relay_mu_;
  std::shared_ptr<IRelayClient> relay_;
  mutable std::mutex peer_mu_;
  std::weak_ptr<IChatHistoryPeerClient> peer_client_; // peer_mu_
  RelayReceivePipeline& receive_pipeline_;
  InboxController& inbox_;
  AttachmentFetchWorkflow* attachment_downloads_ = nullptr;
  std::function<void()> on_messages_changed_;
};

} // namespace pp::messaging
