#pragma once

#include "delivery/RelayClients.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/IdentityStore.h"
#include "messaging/ChatSyncLogic.h"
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
  /** The known gap, then what follows the newest message held; a private chat's gap this leaves is asked for too. */
  Roe<ChatSyncResult> TailSync(const std::string& thread_id);
  void TailSyncAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  /** A public chat's numbers from `gap_min` to `gap_max`; a private chat's whole gap (RetryGapSync), whatever named. */
  Roe<ChatSyncResult> RepairGap(const std::string& thread_id, uint64_t gap_min, uint64_t gap_max);
  void RepairGapAsync(const std::string& thread_id, uint64_t gap_min, uint64_t gap_max,
                      std::function<void(Roe<ChatSyncResult>)> on_done);
  /** TailSync, then one older-history page when applicable. */
  Roe<ChatSyncResult> UserInitiatedSync(const std::string& thread_id);
  void UserInitiatedSyncAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  /**
   * Gap banner: repair known gap range only (not unsent outbox). A private chat's, hole by hole: each asked for with
   * the messages held on both sides of it, at most kMaxSyncPages asks.
   */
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
    /** The highest number taken of it, 0: none. */
    uint64_t last = 0;
  };
  /** A private chat's sync on its way: what it asked and took so far, and the end to tell. */
  struct PrivateSync {
    std::string thread_id;
    uint32_t session_epoch = 1;
    size_t asks = 0;
    ChatSyncResult taken;
    std::function<void(Roe<ChatSyncResult>)> on_done;
  };
  void FetchPageAsync(const std::string& thread_id, ChatHistoryRequest request,
                      std::function<void(Roe<SyncPage>)> on_done);
  /**
   * Page after page up from the request's lower bound, while each moves the contiguous run (chat_sync::NextPageMin), at
   * most kMaxSyncPages. `pages` and `taken`: what this sync did so far.
   */
  void FetchUpAsync(const std::string& thread_id, ChatHistoryRequest request,
                    std::function<void(Roe<ChatSyncResult>)> on_done, size_t pages = 0, ChatSyncResult taken = {});
  /** A private chat's holes past `from`, each asked for and taken, then `on_done`. */
  void RepairHolesAsync(const std::shared_ptr<PrivateSync>& sync, uint64_t from);
  /** `request`, then on from where its page ended (chat_sync::AskOnFrom), while `sync` may ask; `then` last. */
  void AskUpAsync(const std::shared_ptr<PrivateSync>& sync, ChatHistoryRequest request, std::function<void()> then);
  void FollowPrivateAsync(const Thread& thread, const PeerSyncState& state, ChatHistoryRequest request,
                          std::function<void(Roe<ChatSyncResult>)> on_done, ChatSyncResult taken);
  /** The next hole of a private chat, as the rows say (chat_sync::NextHole). */
  std::optional<chat_sync::Hole> NextHole(const Thread& thread, uint32_t session_epoch, const PeerSyncState& state,
                                          uint64_t from) const;
  /**
   * The numbers a private chat's answer says its sender does not have: between two messages next to each other on a
   * page that the device at the other end of the link signed itself. `below` and `above` are next to each other on
   * `page`.
   */
  bool CloseIfNoneBetween(const Thread& thread, const ChatHistoryResponse& page, const RelayEnvelope& below,
                          const RelayEnvelope& above);
  /**
   * The same for the numbers before the first message held of an epoch the peer moved to: asked for from 1 on, its
   * device gave a page that begins with that message, signed by itself. Not in a chat with a floor.
   */
  bool CloseIfNoneBefore(const Thread& thread, const ChatHistoryRequest& request, const ChatHistoryResponse& page,
                         const RelayEnvelope& first);
  /** `envelope` is of the peer's numbering and signed by the very device that gave `page`. */
  bool FromItsOwnDevice(const Thread& thread, const ChatHistoryResponse& page, const RelayEnvelope& envelope) const;
  Roe<ChatSyncResult> RepairKnownGap(const std::string& thread_id);
  void RepairKnownGapAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done);
  void FollowNewestAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done,
                         ChatSyncResult taken);
  void MergeSyncResult(ChatSyncResult& aggregate, const ChatSyncResult& partial) const;
  void AdvanceContiguousThroughStoredSeqs(const std::string& thread_id, uint32_t session_epoch);
  Roe<ChatHistoryRequest> BuildRequest(const Thread& thread, uint32_t session_epoch, uint64_t history_floor_seq,
                                       std::optional<uint64_t> min_sender_seq, std::optional<uint64_t> max_sender_seq,
                                       size_t limit, const std::string& order) const;
  Roe<SyncPage> IngestHistoryResponse(const std::string& thread_id, const ChatHistoryRequest& request,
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
