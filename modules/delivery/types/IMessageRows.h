#pragma once

#include "common/Error.h"
#include "delivery/types/MessageRecordTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * The message rows as delivery uses them: a send of ours appends its row, the outbox marks a send's outcome on it
 * (DeliveryRowMark), and the reaction cap counts what is aimed at a message (OutboundMessage).
 * The conversation's transcript port is this and more; the app's thread store fills both over the same rows.
 */
class IMessageRows {
public:
  virtual ~IMessageRows() = default;

  /**
   * The message as its chat's newest row. Where it is one to read, its chat's place in the list follows: `updated_at`
   * and `last_sent_at` become the message's (MessageGotMs, MessageShownMs), as one pair never lower than the chat has,
   * but for a chat not listed yet, which takes them as they are. Chats are listed by that pair, the highest first.
   */
  virtual Roe<ThreadMessage> AppendMessage(const ThreadMessage& message) = 0;
  /** One message by id (nullopt when unknown). */
  virtual Roe<std::optional<ThreadMessage>> GetMessage(const std::string& thread_id,
                                                       const std::string& message_id) const = 0;
  /**
   * A send's outcome on one row: its delivery state, and its transport when one is given — nothing else, so a mark
   * that lands after the row was rewritten (an edit of ours blanked) never brings its old words back.
   * `unless_delivered`: left alone when the row already shows delivered. false when nothing changed (unknown id, or
   * delivered under `unless_delivered`).
   */
  virtual Roe<bool> UpdateMessageDelivery(const std::string& thread_id, const std::string& message_id,
                                          MessageDelivery delivery, std::optional<MessageTransport> transport,
                                          bool unless_delivered) = 0;
  /**
   * Notes `relay_key` among the relays that carried a message (ThreadMessage::relays), once: a key the row has already
   * is left as it is. Nothing else of the row changes. false when nothing changed (unknown id, or the key held).
   */
  virtual Roe<bool> AddMessageRelay(const std::string& thread_id, const std::string& message_id,
                                    const std::string& relay_key) = 0;
  /** Every annotation row aimed at `target_message_id` (cheap: no row is read). */
  virtual Roe<int64_t> CountAnnotationsForTarget(const std::string& thread_id,
                                                 const std::string& target_message_id) const = 0;
  /** Annotation rows aimed at `target_message_id`. */
  virtual Roe<std::vector<ThreadMessage>> GetAnnotationsForTarget(const std::string& thread_id,
                                                                  const std::string& target_message_id) const = 0;
};

} // namespace pp::delivery
