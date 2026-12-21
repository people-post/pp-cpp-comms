#include "delivery/RelayPayLines.h"

#include "delivery/types/MessageKinds.h"

#include "common/ValueJson.h"

#include "delivery/types/Names.h"

namespace pp::delivery {
namespace relay_pay_line {

namespace {

TranscriptChatAction PayAction(const RelayId& relay_id) {
  Object payload;
  payload.set("type", kPayActionType);
  payload.set("relay_id", relay_id.ToString());
  return TranscriptChatAction{.label = {}, .message = {}, .payload = DumpJson(payload)}; // the app labels it
}

/** A Local line of `control_type` about `subject` (its deterministic id), `detail` kept in its payload. */
ThreadMessage Local(const std::string& thread_id, const char* control_type, const std::string& subject,
                    const Object& detail, const int64_t now_ms) {
  Object payload;
  payload.set("control_type", control_type);
  payload.set("detail", DumpJson(detail));
  ThreadMessage message;
  message.id = LocalLineId(control_type, subject);
  message.thread_id = thread_id;
  message.sender_contact_id = kLocalSelfContactId;
  message.content_type = ChatContentType::System;
  message.payload_json = DumpJson(payload);
  message.timestamp = now_ms;
  message.delivery = MessageDelivery::Local; // kept, never sent
  message.relay_visible = false;
  return message;
}

Object Base(const RelayId& relay_id, const std::string& owner) {
  Object detail;
  detail.set("relay_id", relay_id.ToString());
  detail.set("owner", owner);
  return detail;
}

std::string Subject(const RelayId& relay_id, const std::string& more) {
  return relay_id.ToString() + "-" + more;
}

} // namespace

std::optional<NodePayCardState> CardState(const RelayPayQuote& quote) {
  switch (quote.state) {
    case RelayPayState::kCredited:
      return NodePayCardState::Credited;
    case RelayPayState::kExpired:
      return NodePayCardState::Expired;
    case RelayPayState::kPending:
      return quote.seen > 0 && quote.received + quote.seen >= quote.amount ? NodePayCardState::Seen
                                                                           : NodePayCardState::Pending;
    default:
      return std::nullopt;
  }
}

std::vector<ThreadMessage> PayLines(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                    const RelayPayQuote& quote, const bool payable, const int64_t now_ms) {
  std::vector<ThreadMessage> lines;
  const auto state = CardState(quote);
  if (quote.HasQuote() && !quote.reference.empty() && state) {
    Object detail = Base(relay_id, owner);
    detail.set("reference", quote.reference);
    detail.set("state", std::string(NodePayCardStateName(*state)));
    detail.set("network", quote.network);
    detail.set("amount", std::to_string(quote.amount)); // decimal strings, as the quote's
    detail.set("received", std::to_string(quote.received));
    detail.set("seen", std::to_string(quote.seen));
    detail.set("payable", payable);
    ThreadMessage card = Local(thread_id, kCardControlType, Subject(relay_id, quote.reference), detail, now_ms);
    if (payable) {
      card.chat_actions.push_back(PayAction(relay_id));
    }
    lines.push_back(std::move(card));
  }
  const int64_t until = quote.state == RelayPayState::kCredited ? quote.paid_until : quote.admitted_until;
  if (until > now_ms) {
    Object detail = Base(relay_id, owner);
    detail.set("until", until);
    lines.push_back(Local(thread_id, kSeenControlType, Subject(relay_id, std::to_string(until)), detail, now_ms));
  }
  if (quote.paid_until > now_ms && quote.paid_until - now_ms < kEndingNoticeMs) {
    Object detail = Base(relay_id, owner);
    detail.set("until", quote.paid_until); // the end, not the days left: every device stores the same line
    ThreadMessage ending =
        Local(thread_id, kEndingControlType, Subject(relay_id, std::to_string(quote.paid_until)), detail, now_ms);
    ending.chat_actions.push_back(PayAction(relay_id));
    lines.push_back(std::move(ending));
  }
  return lines;
}

std::optional<ThreadMessage> StopsLine(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                       const std::optional<RelayEndNotice>& end, const int64_t now_ms) {
  if (!end || end->ends_at <= 0) {
    return std::nullopt; // none, or withdrawn
  }
  Object detail = Base(relay_id, owner);
  detail.set("until", end->ends_at);
  return Local(thread_id, kStopsControlType, Subject(relay_id, std::to_string(end->ends_at)), detail, now_ms);
}

bool ShowsTheSame(const ThreadMessage& kept, const ThreadMessage& line) {
  const auto a = ReadNodeRelayLine(kept);
  const auto b = ReadNodeRelayLine(line);
  return a && b && a->kind == b->kind && a->card_state == b->card_state && a->received == b->received &&
         a->seen == b->seen && a->payable == b->payable;
}

bool IsPayLine(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::System) {
    return false;
  }
  const std::string type = ControlTypeOf(message);
  return type == kCardControlType || type == kSeenControlType || type == kEndingControlType ||
         type == kStopsControlType;
}

} // namespace relay_pay_line
} // namespace pp::delivery
