#include "messaging/hub/RelayOwnerPay.h"

#include "conversation/NodeRelayChat.h"
#include "delivery/hub/NodeRelayAccess.h"
#include "delivery/hub/OwnerKey.h"

#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

RelayOwnerPay::RelayOwnerPay(NodeRelayAccess& relays, std::function<NodeRelayChat*()> chat)
    : relays_(relays), chat_(std::move(chat)) {}

Roe<RelayOffersAnswer> RelayOwnerPay::OffersAnswer(const RelayId& relay_id) {
  NodeRelayPayments* const payments = relays_.Payments(kOwner);
  auto answer =
      payments ? payments->OffersAnswer(relay_id) : Roe<RelayOffersAnswer>(Error(NodeRelaysWorkflow::kClosed));
  if (NodeRelayChat* const chat = answer ? chat_() : nullptr) {
    chat->NoteOffers(relay_id, *answer); // the owner's node stops: a line, once
  }
  return answer;
}

Roe<NodeRelayPayment> RelayOwnerPay::Quote(const RelayId& relay_id, const uint64_t periods) {
  NodeRelayPayments* const payments = relays_.Payments(kOwner);
  auto quote =
      payments ? payments->Quote(relay_id, periods) : Roe<NodeRelayPayment>(Error(NodeRelaysWorkflow::kClosed));
  Note(relay_id, quote);
  return quote;
}

Roe<NodeRelayPayment> RelayOwnerPay::Status(const RelayId& relay_id) {
  NodeRelayPayments* const payments = relays_.Payments(kOwner);
  auto status = payments ? payments->Status(relay_id) : Roe<NodeRelayPayment>(Error(NodeRelaysWorkflow::kClosed));
  Note(relay_id, status);
  return status;
}

void RelayOwnerPay::Note(const RelayId& relay_id, const Roe<NodeRelayPayment>& payment) const {
  if (!payment || payment->revoked || payment->outcome != RelayPayQuoteOutcome::kAnswered) {
    return;
  }
  if (NodeRelayChat* const chat = chat_()) {
    chat->NotePayment(relay_id, payment->quote, !payment->request_text.empty());
  }
}

} // namespace pp::messaging
