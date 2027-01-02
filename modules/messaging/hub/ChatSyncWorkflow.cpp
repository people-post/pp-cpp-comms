#include "messaging/hub/ChatSyncWorkflow.h"

#include "delivery/RelayClients.h"
#include "messaging/hub/InboxController.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "messaging/ChatSyncLogic.h"
#include "conversation/ThreadTimelineIngest.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/types/MessagingJson.h"
#include "core/directory/DirectoryCodecs.h"
#include "delivery/RelayWirePayload.h"
#include "delivery/types/MessagingLimits.h"
#include "core/people/ContactTypes.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <thread>
#include "common/runtime/AppRuntime.h"
#include "core/runtime/AppLifecycle.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

/** The most pages one sync asks for going up: the rest comes with the next sync. */
constexpr size_t kMaxSyncPages = 10;

/** It says that it is the chat's peer's, in the chat's own numbering at `session_epoch`. Nothing is verified here. */
bool OfPeersNumbering(const Thread& thread, const uint32_t session_epoch, const RelayEnvelope& envelope) {
  return envelope.sender_contact_id == thread.peer_identity_value && envelope.session_epoch == session_epoch &&
         envelope.route.channel == thread.channel && envelope.recipient_device.empty();
}

} // namespace

ChatSyncWorkflow::ChatSyncWorkflow(IThreadStore& store, IdentityStore& identity, std::shared_ptr<IRelayClient> relay,
                                   RelayReceivePipeline& receive_pipeline, InboxController& inbox,
                                   std::weak_ptr<IChatHistoryPeerClient> peer_client)
    : store_(store),
      identity_(identity),
      relay_(std::move(relay)),
      peer_client_(std::move(peer_client)),
      receive_pipeline_(receive_pipeline),
      inbox_(inbox) {}

void ChatSyncWorkflow::SetOnMessagesChanged(std::function<void()> callback) {
  on_messages_changed_ = std::move(callback);
}

void ChatSyncWorkflow::SetAttachmentDownloads(AttachmentFetchWorkflow* downloads) {
  attachment_downloads_ = downloads;
}

void ChatSyncWorkflow::SetHistoryRelay(std::shared_ptr<IRelayClient> relay) {
  std::lock_guard lock(relay_mu_);
  relay_ = std::move(relay);
}

std::shared_ptr<IRelayClient> ChatSyncWorkflow::HistoryRelay() const {
  std::lock_guard lock(relay_mu_);
  return relay_;
}

void ChatSyncWorkflow::SetPeerHistoryClient(std::weak_ptr<IChatHistoryPeerClient> peer_client) {
  std::lock_guard lock(peer_mu_);
  peer_client_ = std::move(peer_client);
}

std::shared_ptr<IChatHistoryPeerClient> ChatSyncWorkflow::PeerHistoryClient() const {
  std::lock_guard lock(peer_mu_);
  return peer_client_.lock();
}

Roe<ChatHistoryRequest> ChatSyncWorkflow::BuildRequest(const Thread& thread, const uint32_t session_epoch,
                                                       const uint64_t history_floor_seq,
                                                       const std::optional<uint64_t> min_sender_seq,
                                                       const std::optional<uint64_t> max_sender_seq, const size_t limit,
                                                       const std::string& order) const {
  auto local_identity = identity_.Get();
  if (!local_identity) {
    return local_identity.error();
  }
  if (thread.peer_identity_kind.empty() || thread.peer_identity_value.empty()) {
    return Error("Direct thread missing peer identity");
  }

  ChatHistoryRequest request;
  // Both parties by Account ID, on the relay and over a link alike.
  if (local_identity->account_id.empty() || thread.peer_identity_value.rfind("account:", 0) != 0) {
    return Error("Direct thread missing an Account ID for history");
  }
  request.requester_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
  request.requester_identity_value = local_identity->account_id;
  request.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
  request.peer_identity_value = thread.peer_identity_value;
  request.channel = thread.channel;
  request.session_epoch = session_epoch;
  request.order = order;
  chat_sync::BoundHistoryRequest(request, history_floor_seq, min_sender_seq, max_sender_seq, limit);
  return request;
}

bool ChatSyncWorkflow::PassesEmptyGapGuard(const std::string& thread_id, const uint32_t session_epoch,
                                           const std::string& seq_owner, const uint64_t gap_max) const {
  SeqRangeQuery query;
  query.session_epoch = session_epoch;
  query.seq_owner_contact_id = seq_owner;
  query.min_sender_seq = gap_max + 1;
  query.limit = 1;
  auto rows = store_.GetMessagesBySeqRange(thread_id, query);
  if (!rows) {
    return false;
  }
  return rows->empty();
}

bool ChatSyncWorkflow::FromItsOwnDevice(const Thread& thread, const ChatHistoryResponse& page,
                                        const RelayEnvelope& envelope) const {
  return OfPeersNumbering(thread, page.session_epoch, envelope) &&
         receive_pipeline_.SignedByDevice(envelope, page.answered_by);
}

bool ChatSyncWorkflow::CloseIfNoneBefore(const Thread& thread, const ChatHistoryRequest& request,
                                         const ChatHistoryResponse& page, const RelayEnvelope& first) {
  if (request.min_sender_seq != uint64_t{1} || request.order != "asc" || first.sender_seq <= 1) {
    return false;
  }
  const auto state = store_.GetPeerSyncState(thread.id, page.session_epoch);
  if (!state || state->phase != PeerSyncPhase::Gap ||
      std::max(state->contiguous_peer_seq, state->history_floor_seq) != 0 ||
      state->loaded_min_seq != first.sender_seq || !FromItsOwnDevice(thread, page, first)) {
    return false;
  }
  auto closed = receive_pipeline_.Timeline().CloseBetween(thread.id, page.session_epoch, chat_sync::SeqOwner(thread), 0,
                                                          first.sender_seq);
  return closed && *closed;
}

bool ChatSyncWorkflow::CloseIfNoneBetween(const Thread& thread, const ChatHistoryResponse& page,
                                          const RelayEnvelope& below, const RelayEnvelope& above) {
  if (above.sender_seq <= below.sender_seq + 1) {
    return false;
  }
  const auto state = store_.GetPeerSyncState(thread.id, page.session_epoch);
  if (!state || state->phase == PeerSyncPhase::Compromised) {
    return false;
  }
  const uint64_t run = std::max(state->contiguous_peer_seq, state->history_floor_seq);
  if (run < below.sender_seq || run + 1 >= above.sender_seq || !FromItsOwnDevice(thread, page, below) ||
      !FromItsOwnDevice(thread, page, above)) {
    return false;
  }
  auto closed = receive_pipeline_.Timeline().CloseBetween(thread.id, page.session_epoch, chat_sync::SeqOwner(thread),
                                                          below.sender_seq, above.sender_seq);
  return closed && *closed;
}

Roe<ChatSyncWorkflow::SyncPage> ChatSyncWorkflow::IngestHistoryResponse(const std::string& thread_id,
                                                                        const ChatHistoryRequest& request,
                                                                        ChatHistoryResponse response,
                                                                        const MessageTransport transport) {
  if (response.session_epoch != request.session_epoch) {
    return Error("History response epoch mismatch");
  }

  SyncPage page{.result = {}, .has_more = response.has_more};
  ChatSyncResult& result = page.result;
  bool changed = false;

  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    return Error("Thread not found");
  }
  auto sync_state = store_.GetPeerSyncState(thread_id, request.session_epoch);
  if (!sync_state) {
    return sync_state.error();
  }
  const bool authorized_older_backfill = chat_sync::AuthorizedOlderBackfill(request, *sync_state);

  auto identity = identity_.Get();
  const std::string local_account_id = identity ? (*identity).account_id : std::string{};

  chat_sync::PutInOrder(response.messages, authorized_older_backfill);

  // No more than was asked for (and never past the batch cap), whatever the responder sent.
  const size_t cap = chat_sync::HistoryResponseCap(request);
  size_t taken = 0;
  const bool private_chat = (*thread)->channel == ThreadChannel::E2e;
  const bool says_what_is_not = private_chat && !authorized_older_backfill && !response.left_out;
  const RelayEnvelope* before = nullptr;
  for (const RelayEnvelope& envelope : response.messages) {
    if (taken++ >= cap) {
      break;
    }
    if (says_what_is_not && (before ? CloseIfNoneBetween(**thread, response, *before, envelope)
                                    : CloseIfNoneBefore(**thread, request, response, envelope))) {
      result.empty_gap_closed = true;
    }
    before = &envelope;
    const bool of_this_numbering = OfPeersNumbering(**thread, request.session_epoch, envelope);
    if (auto removed = store_.WasMessageRemoved(RemovedMessageSender(envelope.sender_contact_id, local_account_id),
                                                envelope.message_id);
        removed && *removed) {
      // Its chat was cleared or deleted here: history brings none of it back. What follows it is still asked for.
      if (of_this_numbering && receive_pipeline_.SignedByDevice(envelope, envelope.sender_device)) {
        page.last = std::max(page.last, envelope.sender_seq);
      }
      continue;
    }
    const RelayReceiveOutcome outcome =
        receive_pipeline_.ProcessEnvelope(envelope, local_account_id, authorized_older_backfill, transport);
    if (of_this_numbering && outcome.sender_verified) {
      page.last = std::max(page.last, envelope.sender_seq); // the number its sender gave it, not one the page names
    }
    if (outcome.in_place) {
      inbox_.NotifyChatOrderMoved(outcome.thread_id);
    }
    if (outcome.persisted) {
      ++result.ingested;
      changed = true;
      if (!outcome.thread_id.empty() && !outcome.deleted_by_sender) {
        // As on both relay paths: what we sent ourselves from another device and bookkeeping records are no unread.
        if (!outcome.suppress_inbox_chrome) {
          inbox_.OnInboundMessagePersisted(outcome.thread_id, std::nullopt, AppLifecycle::IsUserAttentive());
        }
        // The stored, decrypted message — never the wire payload (ciphertext).
        if (attachment_downloads_ && outcome.persisted_message &&
            outcome.persisted_message->content_type == ChatContentType::Attachment) {
          attachment_downloads_->EnqueueFromMessage(outcome.thread_id, *outcome.persisted_message);
        }
      }
    }
  }

  if (!private_chat && result.ingested == 0 && !response.has_more && request.min_sender_seq && request.max_sender_seq) {
    // In the timeline's turn, from the guard to the write: a copy above the gap committed meanwhile is not dropped.
    auto closed =
        receive_pipeline_.Timeline().UpdateSyncState(thread_id, request.session_epoch, [&](PeerSyncState& state) {
          if (!PassesEmptyGapGuard(thread_id, request.session_epoch, chat_sync::SeqOwner(**thread),
                                   *request.max_sender_seq)) {
            return false;
          }
          chat_sync::CloseEmptyGap(state, *request.min_sender_seq, *request.max_sender_seq);
          result.empty_gap_closed = true;
          return true;
        });
    if (!closed && !result.empty_gap_closed) {
      return closed.error(); // the state not read (as before); one not kept still counts as closed, as before
    }
  }

  if (!private_chat && (result.ingested > 0 || result.empty_gap_closed)) {
    AdvanceContiguousThroughStoredSeqs(thread_id, request.session_epoch);
  }

  if (changed && on_messages_changed_) {
    on_messages_changed_();
  }

  return page;
}

void ChatSyncWorkflow::AdvanceContiguousThroughStoredSeqs(const std::string& thread_id, const uint32_t session_epoch) {
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    return;
  }
  const std::string seq_owner = chat_sync::SeqOwner(**thread);
  // In the timeline's turn: a copy committed meanwhile neither drops this advance nor is dropped by it.
  (void)receive_pipeline_.Timeline().UpdateSyncState(thread_id, session_epoch, [&](PeerSyncState& state) {
    return thread_timeline::AdvanceContiguous(state, [&](const uint64_t seq) {
      SeqRangeQuery query;
      query.session_epoch = session_epoch;
      query.seq_owner_contact_id = seq_owner;
      query.min_sender_seq = seq;
      query.max_sender_seq = seq;
      query.limit = 1;
      auto rows = store_.GetMessagesBySeqRange(thread_id, query);
      return rows && !rows->empty();
    });
  });
}

Roe<ChatSyncResult> ChatSyncWorkflow::FetchChatTargetMessages(const std::string& thread_id,
                                                              ChatHistoryRequest request) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto result_future = result_promise->get_future();
  FetchChatTargetMessagesAsync(thread_id, std::move(request), [result_promise](Roe<ChatSyncResult> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  // Tests / sync callers: peer path may complete on Amp callbacks; park briefly.
  constexpr auto kWait = std::chrono::milliseconds(12000);
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return Error("Chat history sync timed out");
  }
  return result_future.get();
}

void ChatSyncWorkflow::FetchChatTargetMessagesAsync(const std::string& thread_id, ChatHistoryRequest request,
                                                    std::function<void(Roe<ChatSyncResult>)> on_done) {
  FetchPageAsync(thread_id, std::move(request), [on_done = std::move(on_done)](Roe<SyncPage> page) {
    if (on_done) {
      on_done(page ? Roe<ChatSyncResult>(page->result) : Roe<ChatSyncResult>(page.error()));
    }
  });
}

void ChatSyncWorkflow::FetchUpAsync(const std::string& thread_id, ChatHistoryRequest request,
                                    std::function<void(Roe<ChatSyncResult>)> on_done, const size_t pages,
                                    ChatSyncResult taken) {
  auto on_page = [this, thread_id, request, on_done = std::move(on_done), pages, taken](Roe<SyncPage> page) mutable {
    if (!page) {
      // What came before the page that failed is taken: the sync did that much.
      on_done(pages == 0 ? Roe<ChatSyncResult>(page.error()) : Roe<ChatSyncResult>(taken));
      return;
    }
    MergeSyncResult(taken, page->result);
    const auto state = store_.GetPeerSyncState(thread_id, request.session_epoch);
    const auto next = state ? chat_sync::NextPageMin(request, *state, page->has_more) : std::nullopt;
    if (!next || pages + 1 >= kMaxSyncPages) {
      on_done(taken);
      return;
    }
    request.min_sender_seq = *next;
    FetchUpAsync(thread_id, std::move(request), std::move(on_done), pages + 1, taken);
  };
  FetchPageAsync(thread_id, std::move(request), std::move(on_page));
}

void ChatSyncWorkflow::FetchPageAsync(const std::string& thread_id, ChatHistoryRequest request,
                                      std::function<void(Roe<SyncPage>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<SyncPage> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  // The peer client this sync begins with, held to its end (a detach meanwhile leaves it answering "detached").
  const std::shared_ptr<IChatHistoryPeerClient> peer = PeerHistoryClient();

  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    finish(Error("Thread not found"));
    return;
  }
  if ((*thread)->kind != ThreadKind::Direct || !ThreadChannelIsE2e((*thread)->channel)) {
    finish(Error("Sync requires E2E direct thread"));
    return;
  }

  auto sync_state = store_.GetPeerSyncState(thread_id, request.session_epoch);
  if (!sync_state) {
    finish(sync_state.error());
    return;
  }
  if (sync_state->phase == PeerSyncPhase::Compromised) {
    finish(Error("Sync disabled while thread is compromised"));
    return;
  }

  if (request.limit == 0) {
    request.limit = kDefaultTailSyncLimit;
  }
  request.limit = std::min(request.limit, kMaxPollBatchMessages);

  auto ingest_and_finish = [this, thread_id, request, finish](Roe<ChatHistoryResponse> response,
                                                              MessageTransport transport) {
    if (!response) {
      finish(response.error());
      return;
    }
    finish(IngestHistoryResponse(thread_id, request, std::move(*response), transport));
  };

  if (peer && peer->IsPeerReachable(request.peer_identity_value)) {
    peer->FetchChatHistoryAsync(
        request, [this, thread_id, request, finish, ingest_and_finish](Roe<ChatHistoryResponse> peer_response) {
          auto continue_on_worker = [this, thread_id, request, finish, ingest_and_finish,
                                     peer_response = std::move(peer_response)]() mutable {
            if (peer_response) {
              ingest_and_finish(std::move(peer_response), MessageTransport::Direct);
              return;
            }
            const std::shared_ptr<IRelayClient> relay = HistoryRelay();
            if (!relay) {
              finish(Error("Relay client not configured"));
              return;
            }
            auto response = relay->FetchChatHistory(request);
            if (!response) {
              finish(response.error());
              return;
            }
            ingest_and_finish(std::move(response), MessageTransport::Relay);
          };
          // Amp completions may arrive off-worker; tests often have no AppRuntime pool.
          if (AppRuntime::IsRunning()) {
            AppRuntime::PostWorkerNormal(std::move(continue_on_worker));
          } else {
            continue_on_worker();
          }
        });
    return;
  }

  const std::shared_ptr<IRelayClient> relay = HistoryRelay();
  if (!relay) {
    finish(Error("Relay client not configured"));
    return;
  }
  auto response = relay->FetchChatHistory(request);
  if (!response) {
    finish(response.error());
    return;
  }
  ingest_and_finish(std::move(response), MessageTransport::Relay);
}

Roe<ChatSyncResult> ChatSyncWorkflow::TailSync(const std::string& thread_id) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto result_future = result_promise->get_future();
  TailSyncAsync(thread_id, [result_promise](Roe<ChatSyncResult> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  constexpr auto kWait = std::chrono::milliseconds(12000);
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return Error("Chat history sync timed out");
  }
  return result_future.get();
}

void ChatSyncWorkflow::TailSyncAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<ChatSyncResult> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  RepairKnownGapAsync(thread_id, [this, thread_id, finish = std::move(finish)](Roe<ChatSyncResult> gap) mutable {
    if (!gap) {
      finish(gap.error());
      return;
    }
    FollowNewestAsync(thread_id, std::move(finish), *gap);
  });
}

void ChatSyncWorkflow::FollowNewestAsync(const std::string& thread_id, std::function<void(Roe<ChatSyncResult>)> on_done,
                                         ChatSyncResult taken) {
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    on_done(Error("Thread not found"));
    return;
  }
  auto session_epoch = store_.GetChatTargetSessionEpoch(thread_id);
  if (!session_epoch) {
    on_done(session_epoch.error());
    return;
  }
  auto sync_state = store_.GetPeerSyncState(thread_id, *session_epoch);
  if (!sync_state) {
    on_done(sync_state.error());
    return;
  }
  if (sync_state->phase == PeerSyncPhase::Compromised) {
    on_done(Error("Sync disabled while thread is compromised"));
    return;
  }
  // A private chat's messages are taken in turn, each page oldest first.
  const bool in_turn = (*thread)->channel == ThreadChannel::E2e;
  auto request = BuildRequest(**thread, *session_epoch, sync_state->history_floor_seq,
                              chat_sync::TailMinSeq(*sync_state), std::nullopt, kDefaultTailSyncLimit, "asc");
  if (!request) {
    on_done(request.error());
    return;
  }
  if (!in_turn || !request->min_sender_seq) {
    // A public chat, or nothing held and nothing cleared: the newest page.
    request->order = "desc";
    FetchChatTargetMessagesAsync(thread_id, *request,
                                 [this, taken, on_done = std::move(on_done)](Roe<ChatSyncResult> page) mutable {
                                   if (page) {
                                     MergeSyncResult(taken, *page);
                                     page = taken;
                                   }
                                   on_done(std::move(page));
                                 });
    return;
  }
  FollowPrivateAsync(**thread, *sync_state, std::move(*request), std::move(on_done), taken);
}

void ChatSyncWorkflow::FollowPrivateAsync(const Thread& thread, const PeerSyncState& state, ChatHistoryRequest request,
                                          std::function<void(Roe<ChatSyncResult>)> on_done, ChatSyncResult taken) {
  auto sync = std::make_shared<PrivateSync>(PrivateSync{.thread_id = thread.id,
                                                        .session_epoch = request.session_epoch,
                                                        .asks = 0,
                                                        .taken = taken,
                                                        .on_done = std::move(on_done)});
  // What is missing before the newest message held was asked for already: only a hole this leaves after it is now.
  const uint64_t newest = std::max(state.loaded_max_seq, state.history_floor_seq);
  AskUpAsync(sync, std::move(request), [this, sync, newest]() {
    sync->asks = 0;
    RepairHolesAsync(sync, newest);
  });
}

void ChatSyncWorkflow::AskUpAsync(const std::shared_ptr<PrivateSync>& sync, ChatHistoryRequest request,
                                  std::function<void()> then) {
  ++sync->asks;
  auto on_page = [this, sync, request, then = std::move(then)](Roe<SyncPage> page) mutable {
    if (!page) {
      // What came before the page that failed is taken: the sync did that much.
      const bool nothing_yet = sync->asks == 1 && sync->taken.ingested == 0 && !sync->taken.empty_gap_closed;
      sync->on_done(nothing_yet ? Roe<ChatSyncResult>(page.error()) : Roe<ChatSyncResult>(sync->taken));
      return;
    }
    MergeSyncResult(sync->taken, page->result);
    const auto next = chat_sync::AskOnFrom(request, page->last, page->has_more);
    if (!next || sync->asks >= kMaxSyncPages) {
      then();
      return;
    }
    request.min_sender_seq = *next;
    AskUpAsync(sync, std::move(request), std::move(then));
  };
  FetchPageAsync(sync->thread_id, std::move(request), std::move(on_page));
}

std::optional<chat_sync::Hole> ChatSyncWorkflow::NextHole(const Thread& thread, const uint32_t session_epoch,
                                                          const PeerSyncState& state, const uint64_t from) const {
  SeqRangeQuery query;
  query.session_epoch = session_epoch;
  query.seq_owner_contact_id = chat_sync::SeqOwner(thread);
  const auto nearest = [&](SeqRangeQuery one) -> std::optional<uint64_t> {
    one.limit = 1;
    const auto rows = store_.GetMessagesBySeqRange(thread.id, one);
    return rows && !rows->empty() ? rows->front().sender_seq : std::nullopt;
  };
  return chat_sync::NextHole(state, from,
                             {.in_turn =
                                  [&](const uint64_t first, const uint64_t last) {
                                    SeqRangeQuery up = query;
                                    up.min_sender_seq = first;
                                    up.max_sender_seq = last;
                                    return store_.LastHeldInTurn(thread.id, up).valueOr(first - 1);
                                  },
                              .from =
                                  [&](const uint64_t first) {
                                    SeqRangeQuery up = query;
                                    up.min_sender_seq = first;
                                    return nearest(up);
                                  },
                              .up_to =
                                  [&](const uint64_t last) {
                                    SeqRangeQuery down = query;
                                    down.max_sender_seq = last;
                                    down.ascending = false;
                                    return nearest(down);
                                  }});
}

void ChatSyncWorkflow::RepairHolesAsync(const std::shared_ptr<PrivateSync>& sync, const uint64_t from) {
  const auto thread = store_.GetThread(sync->thread_id);
  const auto state = store_.GetPeerSyncState(sync->thread_id, sync->session_epoch);
  const auto hole = thread && *thread && state && sync->asks < kMaxSyncPages
                        ? NextHole(**thread, sync->session_epoch, *state, from)
                        : std::nullopt;
  if (!hole) {
    sync->on_done(sync->taken);
    return;
  }
  auto request = BuildRequest(**thread, sync->session_epoch, 0, hole->below, hole->above, kMaxPollBatchMessages, "asc");
  if (!request) {
    sync->on_done(request.error());
    return;
  }
  AskUpAsync(sync, std::move(*request), [this, sync, above = hole->above]() {
    if (!above) {
      sync->on_done(sync->taken);
      return;
    }
    RepairHolesAsync(sync, *above);
  });
}

Roe<ChatSyncResult> ChatSyncWorkflow::RepairGap(const std::string& thread_id, const uint64_t gap_min,
                                                const uint64_t gap_max) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto result_future = result_promise->get_future();
  RepairGapAsync(thread_id, gap_min, gap_max, [result_promise](Roe<ChatSyncResult> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  constexpr auto kWait = std::chrono::milliseconds(12000);
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return Error("Chat history sync timed out");
  }
  return result_future.get();
}

void ChatSyncWorkflow::RepairGapAsync(const std::string& thread_id, const uint64_t gap_min, const uint64_t gap_max,
                                      std::function<void(Roe<ChatSyncResult>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<ChatSyncResult> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    finish(Error("Thread not found"));
    return;
  }
  auto session_epoch = store_.GetChatTargetSessionEpoch(thread_id);
  if (!session_epoch) {
    finish(session_epoch.error());
    return;
  }
  auto sync_state = store_.GetPeerSyncState(thread_id, *session_epoch);
  if (!sync_state) {
    finish(sync_state.error());
    return;
  }
  if (sync_state->phase == PeerSyncPhase::Compromised) {
    finish(Error("Sync disabled while thread is compromised"));
    return;
  }

  if ((*thread)->channel == ThreadChannel::E2e) {
    RepairKnownGapAsync(thread_id, std::move(finish));
    return;
  }
  const auto range = chat_sync::ClampGapRange(gap_min, gap_max, sync_state->history_floor_seq);
  if (!range) {
    finish(ChatSyncResult{});
    return;
  }

  auto request = BuildRequest(**thread, *session_epoch, sync_state->history_floor_seq, range->min, range->max,
                              kMaxPollBatchMessages, "asc");
  if (!request) {
    finish(request.error());
    return;
  }
  FetchUpAsync(thread_id, *request, std::move(finish));
}

void ChatSyncWorkflow::MergeSyncResult(ChatSyncResult& aggregate, const ChatSyncResult& partial) const {
  aggregate.ingested += partial.ingested;
  aggregate.empty_gap_closed = aggregate.empty_gap_closed || partial.empty_gap_closed;
}

Roe<ChatSyncResult> ChatSyncWorkflow::RepairKnownGap(const std::string& thread_id) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto result_future = result_promise->get_future();
  RepairKnownGapAsync(thread_id, [result_promise](Roe<ChatSyncResult> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  constexpr auto kWait = std::chrono::milliseconds(12000);
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return Error("Chat history sync timed out");
  }
  return result_future.get();
}

void ChatSyncWorkflow::RepairKnownGapAsync(const std::string& thread_id,
                                           std::function<void(Roe<ChatSyncResult>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<ChatSyncResult> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  auto session_epoch = store_.GetChatTargetSessionEpoch(thread_id);
  if (!session_epoch) {
    finish(session_epoch.error());
    return;
  }
  auto sync_state = store_.GetPeerSyncState(thread_id, *session_epoch);
  if (!sync_state) {
    finish(sync_state.error());
    return;
  }
  auto thread = store_.GetThread(thread_id);
  if (thread && *thread && (*thread)->channel == ThreadChannel::E2e) {
    if (sync_state->phase != PeerSyncPhase::Gap) {
      finish(ChatSyncResult{});
      return;
    }
    RepairHolesAsync(std::make_shared<PrivateSync>(PrivateSync{.thread_id = thread_id,
                                                               .session_epoch = *session_epoch,
                                                               .asks = 0,
                                                               .taken = {},
                                                               .on_done = std::move(finish)}),
                     0);
    return;
  }
  const auto gap = chat_sync::KnownGap(*sync_state);
  if (!gap) {
    finish(ChatSyncResult{});
    return;
  }
  RepairGapAsync(thread_id, gap->min, gap->max, std::move(finish));
}

Roe<ChatSyncResult> ChatSyncWorkflow::ScrollBackfill(const std::string& thread_id) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto result_future = result_promise->get_future();
  ScrollBackfillAsync(thread_id, [result_promise](Roe<ChatSyncResult> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  constexpr auto kWait = std::chrono::milliseconds(12000);
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return Error("Chat history sync timed out");
  }
  return result_future.get();
}

void ChatSyncWorkflow::ScrollBackfillAsync(const std::string& thread_id,
                                           std::function<void(Roe<ChatSyncResult>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<ChatSyncResult> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    finish(Error("Thread not found"));
    return;
  }
  auto session_epoch = store_.GetChatTargetSessionEpoch(thread_id);
  if (!session_epoch) {
    finish(session_epoch.error());
    return;
  }
  auto sync_state = store_.GetPeerSyncState(thread_id, *session_epoch);
  if (!sync_state) {
    finish(sync_state.error());
    return;
  }
  const auto max_seq = chat_sync::OlderBackfillMaxSeq(*sync_state);
  if (!max_seq) {
    finish(ChatSyncResult{});
    return;
  }
  auto request = BuildRequest(**thread, *session_epoch, sync_state->history_floor_seq, std::nullopt, *max_seq,
                              kUserSyncOlderHistoryLimit, "desc");
  if (!request) {
    finish(request.error());
    return;
  }
  FetchChatTargetMessagesAsync(thread_id, *request, std::move(finish));
}

Roe<ChatSyncResult> ChatSyncWorkflow::UserInitiatedSync(const std::string& thread_id) {
  auto result_promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto result_future = result_promise->get_future();
  UserInitiatedSyncAsync(thread_id, [result_promise](Roe<ChatSyncResult> value) {
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  constexpr auto kWait = std::chrono::milliseconds(36000);
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return Error("Chat history sync timed out");
  }
  return result_future.get();
}

void ChatSyncWorkflow::UserInitiatedSyncAsync(const std::string& thread_id,
                                              std::function<void(Roe<ChatSyncResult>)> on_done) {
  auto finish = [on_done = std::move(on_done)](Roe<ChatSyncResult> value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  TailSyncAsync(thread_id, [this, thread_id, finish = std::move(finish)](Roe<ChatSyncResult> tail) mutable {
    if (!tail) {
      finish(tail.error());
      return;
    }
    ScrollBackfillAsync(thread_id, [this, tail = *tail, finish = std::move(finish)](Roe<ChatSyncResult> older) mutable {
      if (!older) {
        finish(older.error());
        return;
      }
      MergeSyncResult(tail, *older);
      finish(tail);
    });
  });
}

Roe<ChatSyncResult> ChatSyncWorkflow::RetryGapSync(const std::string& thread_id) {
  return RepairKnownGap(thread_id);
}

void ChatSyncWorkflow::RetryGapSyncAsync(const std::string& thread_id,
                                         std::function<void(Roe<ChatSyncResult>)> on_done) {
  RepairKnownGapAsync(thread_id, std::move(on_done));
}

} // namespace pp::messaging
