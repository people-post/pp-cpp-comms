#include "delivery/RelayPayLines.h"

#include "delivery/types/MessageKinds.h"

#include "core/types/Localized.h"

#include "common/ValueJson.h"

#include <chrono>
#include <cstdio>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace relay_pay_line {

namespace {

constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;

std::string Shows(const std::string& state, const std::string& received, const std::string& seen, const bool payable) {
  return state + "|" + received + "|" + seen + (payable ? "|pay" : "");
}

TranscriptChatAction PayAction(const RelayId& relay_id) {
  Object payload;
  payload.set("type", kPayActionType);
  payload.set("relay_id", relay_id.ToString());
  return TranscriptChatAction{.label = Localized("node_pay.action.pay"), .message = {}, .payload = DumpJson(payload)};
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

std::optional<Object> DetailOf(const ThreadMessage& message, std::string* control_type) {
  if (message.content_type != ChatContentType::System) {
    return std::nullopt;
  }
  auto payload = TryParseObject(message.payload_json);
  if (!payload) {
    return std::nullopt;
  }
  *control_type = payload->getString("control_type").value_or("");
  if (*control_type != kCardControlType && *control_type != kSeenControlType && *control_type != kEndingControlType &&
      *control_type != kStopsControlType) {
    return std::nullopt;
  }
  return TryParseObject(payload->getString("detail").value_or(""));
}

} // namespace

std::string UtcDay(const int64_t ms) {
  using namespace std::chrono;
  const year_month_day day{floor<days>(sys_time<milliseconds>(milliseconds(ms)))};
  char text[16];
  std::snprintf(text, sizeof(text), "%04d-%02u-%02u", static_cast<int>(day.year()), static_cast<unsigned>(day.month()),
                static_cast<unsigned>(day.day()));
  return text;
}

std::string CardState(const RelayPayQuote& quote) {
  switch (quote.state) {
    case RelayPayState::kCredited:
      return "credited";
    case RelayPayState::kExpired:
      return "expired";
    case RelayPayState::kPending:
      return quote.seen > 0 && quote.received + quote.seen >= quote.amount ? "seen" : "pending";
    default:
      return {};
  }
}

std::vector<ThreadMessage> PayLines(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                    const RelayPayQuote& quote, const bool payable, const int64_t now_ms) {
  std::vector<ThreadMessage> lines;
  if (quote.HasQuote() && !quote.reference.empty() && !CardState(quote).empty()) {
    Object detail = Base(relay_id, owner);
    detail.set("reference", quote.reference);
    detail.set("state", CardState(quote));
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
    detail.set("until", quote.paid_until);
    detail.set("days", (quote.paid_until - now_ms + kDayMs - 1) / kDayMs); // a part of a day counts as one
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
  const auto a = Parse(kept);
  const auto b = Parse(line);
  return a && b && a->kind == b->kind && a->shows == b->shows;
}

std::optional<Parsed> Parse(const ThreadMessage& message) {
  std::string type;
  const auto detail = DetailOf(message, &type);
  if (!detail) {
    return std::nullopt;
  }
  const auto relay_id = RelayId::Parse(detail->getString("relay_id").value_or(""));
  if (!relay_id || relay_id->empty()) {
    return std::nullopt;
  }
  Parsed parsed;
  parsed.relay_id = *relay_id;
  parsed.owner = detail->getString("owner").value_or("");
  parsed.at_ms = detail->getIf<int64_t>("until").value_or(0);
  if (type == kCardControlType) {
    parsed.kind = Kind::Card;
    parsed.reference = detail->getString("reference").value_or("");
    parsed.shows = Shows(detail->getString("state").value_or(""), detail->getString("received").value_or(""),
                         detail->getString("seen").value_or(""), detail->getIf<bool>("payable").value_or(false));
  } else if (type == kSeenControlType) {
    parsed.kind = Kind::Seen;
  } else if (type == kEndingControlType) {
    parsed.kind = Kind::Ending;
  } else {
    parsed.kind = Kind::Stops;
  }
  return parsed;
}

std::optional<std::string> Line(const ThreadMessage& message, const std::string& owner_label) {
  std::string type;
  const auto detail = DetailOf(message, &type);
  if (!detail) {
    return std::nullopt;
  }
  const int64_t at = detail->getIf<int64_t>("until").value_or(0);
  if (type == kCardControlType) {
    const TextArgs args = {{"amount", detail->getString("amount").value_or("")},
                           {"network", detail->getString("network").value_or("")},
                           {"name", owner_label}};
    const std::string state = detail->getString("state").value_or("");
    if (state == "credited") {
      return Localized("node_pay.card.credited", args);
    }
    if (state == "expired") {
      return Localized("node_pay.card.expired", args);
    }
    if (state == "seen") {
      return Localized("node_pay.card.seen", args);
    }
    return Localized("node_pay.card.pending", args);
  }
  if (type == kSeenControlType) {
    return Localized("node_pay.seen", {{"until", UtcDay(at)}, {"until_ms", std::to_string(at)}});
  }
  if (type == kEndingControlType) {
    return Localized("node_pay.ending", {{"days", std::to_string(detail->getIf<int64_t>("days").value_or(0))},
                                         {"until", UtcDay(at)},
                                         {"until_ms", std::to_string(at)}});
  }
  return Localized("node_pay.node_stops", {{"name", owner_label}, {"on", UtcDay(at)}, {"on_ms", std::to_string(at)}});
}

} // namespace relay_pay_line
} // namespace pp::delivery
