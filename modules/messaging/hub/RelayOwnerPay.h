#pragma once

#include "core/net/RelayPayment.h"
#include "delivery/types/NodeRelayPayment.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include "messaging/types/Names.h"

namespace pp::delivery {
class NodeRelayAccess;
} // namespace pp::delivery

namespace pp::conversation {
class NodeRelayChat;
} // namespace pp::conversation

namespace pp::messaging {

/**
 * Paying the owner of a node relay, as a page does it: each call asks the relay (delivery's NodeRelayPayments) and
 * writes what the answer says into the 1:1 chat with the owner (NodeRelayChat), in one step, so no page can take a
 * quote and leave the chat without its line. A refusal, and an answer that says we were revoked, write none.
 *
 * The hub's, for its life: the app's composition root takes it from the hub (ConversationsHub::OwnerPay) and hands it to
 * its pages in the same bundle as the session's four parts, not through the facade. With no profile open every call says NodeRelaysWorkflow::kClosed. The calls block (Amp): a
 * worker.
 */
class RelayOwnerPay {
public:
  /** `relays`: our node relays. `chat`: the chat's lines, null while messaging is down. Both outlive this. */
  RelayOwnerPay(NodeRelayAccess& relays, std::function<NodeRelayChat*()> chat);

  /** NodeRelayPayments::OffersAnswer; the owner's end notice goes into the chat, once. */
  Roe<RelayOffersAnswer> OffersAnswer(const RelayId& relay_id);
  /** NodeRelayPayments::Quote; its card goes into the chat. */
  Roe<NodeRelayPayment> Quote(const RelayId& relay_id, uint64_t periods);
  /** NodeRelayPayments::Status; the card follows, with the lines of what was seen and of the paid time ending. */
  Roe<NodeRelayPayment> Status(const RelayId& relay_id);

private:
  void Note(const RelayId& relay_id, const Roe<NodeRelayPayment>& payment) const;

  NodeRelayAccess& relays_;
  std::function<NodeRelayChat*()> chat_;
};

} // namespace pp::messaging
