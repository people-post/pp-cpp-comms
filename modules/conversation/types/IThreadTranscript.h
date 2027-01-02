#pragma once

#include "common/Error.h"
#include "core/types/ContextBudget.h"
#include "delivery/types/IMessageRows.h"
#include "conversation/types/ThreadRecordTypes.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct ClearMessagesOptions {
  bool forget_memory = false;
};

/**
 * How long the id of a message whose chat was cleared or deleted is remembered (IThreadTranscript::WasMessageRemoved):
 * the relay keeps a record 90 days from when it stored it, before the removal, so the record is gone there 90 days
 * after it at the latest; a day more for the two clocks.
 */
inline constexpr int64_t kRemovedMessageIdKeepMs = 91LL * 24 * 60 * 60 * 1000;

/**
 * The sender WasMessageRemoved takes for an envelope from `envelope_sender` (an Account ID): ours, from another of our
 * devices, is kLocalSelfContactId.
 */
inline std::string RemovedMessageSender(const std::string& envelope_sender, const std::string& local_account_id) {
  return !local_account_id.empty() && envelope_sender == local_account_id ? std::string(kLocalSelfContactId)
                                                                          : envelope_sender;
}

/**
 * The same for a row of `thread` whose sender is `row_sender`: a 1:1 chat's rows name the peer by its contact id, so
 * any row but ours is the chat's peer (its Account ID); a group's rows name the member by its Account ID.
 */
inline std::string RemovedMessageSenderOfRow(const Thread& thread, const std::string& row_sender) {
  if (row_sender == kLocalSelfContactId || thread.kind != ThreadKind::Direct || thread.peer_identity_value.empty()) {
    return row_sender;
  }
  return thread.peer_identity_value;
}

class IThreadTranscript : public IMessageRows {
public:
  ~IThreadTranscript() override = default;

  /** Tests and export only — feature code uses GetMessagesPage / GetMessagesForContext. */
  virtual Roe<std::vector<ThreadMessage>> GetMessages(const std::string& thread_id) const = 0;
  virtual Roe<std::vector<ThreadMessage>> GetMessagesPage(const std::string& thread_id,
                                                          std::optional<int64_t> before_display_order,
                                                          size_t limit = 100) const = 0;
  virtual Roe<std::vector<ThreadMessage>> GetMessagesForContext(const std::string& thread_id,
                                                                const ContextBudget& budget) const = 0;
  virtual Roe<int64_t> CountContextEligibleMessagesAfter(const std::string& thread_id,
                                                         int64_t after_display_order) const = 0;
  virtual Roe<std::vector<ThreadMessage>> GetContextEligibleMessagesAfter(const std::string& thread_id,
                                                                          int64_t after_display_order) const = 0;
  /**
   * AppendMessage for a received message whose numbering has a later one stored already, as row `next_id`: what fills a
   * gap, or an older message fetched from history. It goes right before that row, whose `display_order` it takes; that
   * row and every later one move by one. A summary that covers the place (`compacted_through_display_order` at or after
   * it) never had this message's words: it is forgotten (ClearThreadMemory), to be made again. It is not the chat's news: the chat's `updated_at`, `last_sent_at` and `preview` stay,
   * unless the chat is not listed yet. `next_id` not held: as AppendMessage. One message at a time, also for a page of
   * history (at most a poll's batch).
   *
   * A `display_order` read before the call may name another row after it: the receive path says when one was
   * (ThreadReceiveOutcome::in_place).
   */
  virtual Roe<ThreadMessage> InsertMessageBefore(const ThreadMessage& message, const std::string& next_id) = 0;
  /** Rewrites the row with the message's id: its place (`display_order`) and its `received_at` stay as they are. */
  virtual Roe<bool> UpdateMessage(const ThreadMessage& message) = 0;
  /**
   * Insert, or overwrite the row with the same id (keeps its place in the thread) — for a record one
   * device rewrites as it goes (a group call's summary). The SQLite store does it in one statement;
   * the default (test doubles) is update-then-append.
   */
  virtual Roe<ThreadMessage> UpsertMessage(const ThreadMessage& message) {
    auto updated = UpdateMessage(message);
    if (updated && *updated) {
      return message;
    }
    return AppendMessage(message);
  }
  // IMessageRows (delivery's): AppendMessage, CountAnnotationsForTarget; GetMessage, UpdateMessageDelivery,
  // AddMessageRelay and GetAnnotationsForTarget with the defaults below.

  /** IMessageRows. Default (test doubles): GetMessage, then UpdateMessage. */
  Roe<bool> UpdateMessageDelivery(const std::string& thread_id, const std::string& message_id, MessageDelivery delivery,
                                  std::optional<MessageTransport> transport, bool unless_delivered) override {
    auto found = GetMessage(thread_id, message_id);
    if (!found) {
      return found.error();
    }
    if (!found->has_value() || (unless_delivered && (*found)->delivery == MessageDelivery::Relayed)) {
      return false;
    }
    ThreadMessage row = **found;
    row.thread_id = thread_id;
    row.delivery = delivery;
    if (transport) {
      row.transport = transport;
    }
    return UpdateMessage(row);
  }
  /** IMessageRows. Default (test doubles): GetMessage, then UpdateMessage when the key is new. */
  Roe<bool> AddMessageRelay(const std::string& thread_id, const std::string& message_id,
                            const std::string& relay_key) override {
    if (relay_key.empty()) {
      return false;
    }
    auto found = GetMessage(thread_id, message_id);
    if (!found) {
      return found.error();
    }
    if (!found->has_value() ||
        std::find((*found)->relays.begin(), (*found)->relays.end(), relay_key) != (*found)->relays.end()) {
      return false;
    }
    ThreadMessage row = **found;
    row.thread_id = thread_id;
    row.relays.push_back(relay_key);
    return UpdateMessage(row);
  }
  /** IMessageRows. Default: scan the newest page (test doubles). */
  Roe<std::optional<ThreadMessage>> GetMessage(const std::string& thread_id,
                                               const std::string& message_id) const override {
    auto page = GetMessagesPage(thread_id, std::nullopt, 10000);
    if (!page) {
      return page.error();
    }
    for (const ThreadMessage& message : *page) {
      if (message.id == message_id) {
        return std::optional<ThreadMessage>(message);
      }
    }
    return std::optional<ThreadMessage>();
  }
  /**
   * The rows whose `generation` is one of `generations`, oldest first (a news read's hidden rows). Default: scan the
   * newest page (test doubles); the SQLite store selects them by the column and decrypts only those.
   */
  virtual Roe<std::vector<ThreadMessage>> GetMessagesByGeneration(const std::string& thread_id,
                                                                  const std::vector<std::string>& generations) const {
    auto page = GetMessagesPage(thread_id, std::nullopt, 10000);
    if (!page) {
      return page.error();
    }
    std::vector<ThreadMessage> out;
    for (const ThreadMessage& message : *page) {
      if (message.generation &&
          std::find(generations.begin(), generations.end(), *message.generation) != generations.end()) {
        out.push_back(message);
      }
    }
    return out;
  }
  /** IMessageRows. Default: scan the newest page (test doubles). */
  Roe<std::vector<ThreadMessage>> GetAnnotationsForTarget(const std::string& thread_id,
                                                          const std::string& target_message_id) const override {
    auto page = GetMessagesPage(thread_id, std::nullopt, 10000);
    if (!page) {
      return page.error();
    }
    std::vector<ThreadMessage> out;
    for (const ThreadMessage& message : *page) {
      if (message.content_type == ChatContentType::Annotation && message.target_message_id == target_message_id) {
        out.push_back(message);
      }
    }
    return out;
  }
  /**
   * "Delete for me": wipe the message's content (text, payload, attachment / image references) and keep an id-only
   * tombstone (`ChatContentType::Deleted`) — same row, same id / seq / order — so dedupe and history sync still see the
   * id and never bring the message back. false when the id is unknown. Built on GetMessage and UpdateMessage, for every
   * store.
   */
  Roe<bool> DeleteMessageContent(const std::string& thread_id, const std::string& message_id) {
    auto message = GetMessage(thread_id, message_id);
    if (!message) {
      return message.error();
    }
    if (!message->has_value()) {
      return false;
    }
    if ((*message)->content_type == ChatContentType::Deleted) {
      return true;
    }
    ThreadMessage tombstone = **message;
    tombstone.thread_id = thread_id;
    tombstone.content_type = ChatContentType::Deleted;
    tombstone.text.clear();
    tombstone.payload_json.clear();
    tombstone.content_rml.reset();
    tombstone.chat_actions.clear();
    tombstone.working_set_json.reset();
    tombstone.ai_image_json.reset();
    tombstone.ai_invoke_mode.reset();
    tombstone.target_message_id.reset();
    return UpdateMessage(tombstone);
  }
  virtual Roe<bool> HasMessageId(const std::string& thread_id, const std::string& message_id) const = 0;
  /**
   * Whether `sender`'s message `message_id` was a message of a chat cleared (ClearMessages) or deleted (DeleteThread)
   * here, while the relay may still hold its record (kRemovedMessageIdKeepMs): such a message has no row left for
   * HasMessageId to find, so a copy that comes again — a mailbox read from its start, a sibling's sent copy, a peer's
   * history — would be new. The same for a message a row of that chat withdrew (WithdrawnBy), whether it had come or
   * not: it stays withdrawn; in a private chat also for one a row edited (EditedBy), which would come with the words
   * from before the edit. Per sender: a message id is its sender's, so one contact's ids never drop another's message,
   * and what a row names is kept under who sent that row; `sender` as a row holds it, an Account ID or
   * kLocalSelfContactId (RemovedMessageSender). A store that keeps none: never.
   */
  virtual Roe<bool> WasMessageRemoved(const std::string& sender, const std::string& message_id) const {
    (void)sender;
    (void)message_id;
    return false;
  }
  /**
   * Clears the chat's rows. A store that answers WasMessageRemoved remembers their ids first, and the ids they withdrew
   * or edited as said there (a chat with a peer or a group); it refuses to store a remembered id again. A private
   * chat's floor rises, with the digests of what was removed (IThreadSync::GetPeerSyncState, GetRemovedAtSeq).
   */
  virtual Roe<void> ClearMessages(const std::string& thread_id, const ClearMessagesOptions& options) = 0;
  virtual Roe<std::vector<ThreadMessage>> ExportMessagesUpTo(
      const std::string& thread_id, const std::optional<std::string>& max_message_id) const = 0;
};

} // namespace pp::conversation
