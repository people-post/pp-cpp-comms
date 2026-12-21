#include "delivery/RelayInviteFact.h"

#include "delivery/RelayPayLines.h"
#include "delivery/types/MessageKinds.h"

#include "core/error/AppError.h"
#include "core/types/Localized.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace relay_invite {

namespace {

constexpr char kToUsKey[] = "to_us";

/** A relay_invite system message: `detail` is the Fact's JSON; its text the kind's fallback (an older app shows it). */
ThreadMessage Build(const Object& detail) {
  Object payload;
  payload.set("control_type", kControlType);
  payload.set("detail", DumpJson(detail)); // a system payload keeps its type and one detail string
  ThreadMessage message;
  message.id = util::GenerateUuid();
  message.content_type = ChatContentType::System;
  const MessageKind* kind = FindMessageKind(kControlType);
  message.text = kind != nullptr ? std::string(kind->fallback_text) : std::string();
  message.payload_json = DumpJson(payload);
  message.timestamp = util::NowUnixMs();
  return message;
}

Object Subject(const RelayId& relay_id, const std::string& invitee) {
  Object detail;
  detail.set("relay_id", relay_id.ToString());
  detail.set("invitee", invitee);
  return detail;
}

bool IsOwnerState(const std::string& state) {
  return state == kIssued || state == kRenewed || state == kEnded || state == kRevoked;
}

bool IsAnswer(const std::string& state) {
  return state == kAccepted || state == kDeclined;
}

TranscriptChatAction Action(const char* type, std::string label, const RelayId& relay_id) {
  Object payload;
  payload.set("type", type);
  payload.set("relay_id", relay_id.ToString());
  return TranscriptChatAction{.label = std::move(label), .message = {}, .payload = DumpJson(payload)};
}

/** `fact` as a row's payload (`to_us` kept beside its detail). */
std::string PayloadOf(const Fact& fact) {
  Object detail = Subject(fact.relay_id, fact.invitee);
  if (fact.owner) {
    detail.set("owner", FactFieldToJson(*fact.owner));
  }
  if (fact.invite) {
    detail.set("invite", RelayInviteToJson(*fact.invite));
    detail.set("link", EncodeRelayLink(fact.link).valueOr(""));
  }
  if (fact.answer) {
    detail.set("answer", FactFieldToJson(*fact.answer));
  }
  Object payload;
  payload.set("control_type", kControlType);
  payload.set("detail", DumpJson(detail));
  if (fact.to_us) {
    payload.set(kToUsKey, true);
  }
  return DumpJson(payload);
}

void SetActions(ThreadMessage& row, const Fact& fact) {
  row.chat_actions.clear();
  if (fact.to_us && fact.Live() && !fact.answer) {
    row.chat_actions.push_back(Action(kJoinActionType, Localized("node_invite.action.join"), fact.relay_id));
    row.chat_actions.push_back(Action(kNotNowActionType, Localized("node_invite.action.not_now"), fact.relay_id));
  }
}

} // namespace

bool Fact::Live() const {
  return owner && (owner->state == kIssued || owner->state == kRenewed);
}

bool Fact::Opening() const {
  return owner && owner->state == kIssued;
}

Roe<ThreadMessage> BuildOwner(const RelayInvite& invite, const NodeRelayLink& link, const FactField& owner) {
  if (link.relay_id != invite.relay_id) {
    return Error("relay invite: the link is another relay's");
  }
  if (owner.state != kIssued && owner.state != kRenewed) {
    return Error("relay invite: an invite is issued or renewed");
  }
  auto text = EncodeRelayLink(link);
  if (!text) {
    return text.error();
  }
  Object detail = Subject(invite.relay_id, invite.invitee_account_id);
  detail.set("owner", FactFieldToJson(owner));
  detail.set("invite", RelayInviteToJson(invite));
  detail.set("link", *text);
  return Build(detail);
}

Roe<ThreadMessage> BuildOwnerEnd(const RelayId& relay_id, const std::string& invitee, const FactField& owner) {
  if (relay_id.empty() || invitee.empty() || (owner.state != kEnded && owner.state != kRevoked)) {
    return Error("relay invite: an end names the relay, the invitee and how it ended");
  }
  Object detail = Subject(relay_id, invitee);
  detail.set("owner", FactFieldToJson(owner));
  return Build(detail);
}

Roe<ThreadMessage> BuildAnswer(const RelayId& relay_id, const std::string& invitee, const FactField& answer) {
  if (relay_id.empty() || invitee.empty() || !IsAnswer(answer.state)) {
    return Error("relay invite: an answer names the relay, the invitee and the answer");
  }
  Object detail = Subject(relay_id, invitee);
  detail.set("answer", FactFieldToJson(answer));
  return Build(detail);
}

Roe<std::optional<Fact>> Parse(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::System) {
    return std::optional<Fact>{};
  }
  auto payload = TryParseObject(message.payload_json);
  if (!payload || payload->getString("control_type").value_or("") != kControlType) {
    return std::optional<Fact>{};
  }
  auto detail = TryParseObject(payload->getString("detail").value_or(""));
  if (!detail) {
    return Error("relay invite: malformed");
  }
  Fact fact;
  fact.to_us = payload->getIf<bool>(kToUsKey).value_or(false);
  const auto relay_id = RelayId::Parse(detail->getString("relay_id").value_or(""));
  fact.invitee = detail->getString("invitee").value_or("");
  if (!relay_id || relay_id->empty() || fact.invitee.empty()) {
    return Error("relay invite: no relay or invitee");
  }
  fact.relay_id = *relay_id;
  if (const Object* owner = detail->getObject("owner")) {
    auto field = FactFieldFromJson(*owner);
    if (!field || !IsOwnerState(field->state)) {
      return Error("relay invite: the owner's field is unreadable");
    }
    fact.owner = std::move(*field);
  }
  if (const Object* answer = detail->getObject("answer")) {
    auto field = FactFieldFromJson(*answer);
    if (!field || !IsAnswer(field->state)) {
      return Error("relay invite: the invitee's field is unreadable");
    }
    fact.answer = std::move(*field);
  }
  if (!fact.owner && !fact.answer) {
    return Error("relay invite: no field");
  }
  if (fact.Live()) {
    const Object* invite_json = detail->getObject("invite");
    if (invite_json == nullptr) {
      return Error("relay invite: no invite");
    }
    auto invite = RelayInviteFromJson(*invite_json);
    if (!invite) {
      if (!AppError::IsNewerFormat(invite.error())) {
        return invite.error();
      }
      fact.newer_format = true; // a newer app's invite: a Fact still, read as none
      return std::optional<Fact>(std::move(fact));
    }
    auto link = FindRelayLink(detail->getString("link").value_or(""));
    if (!link || link->relay_id != invite->relay_id || invite->relay_id != fact.relay_id ||
        invite->invitee_account_id != fact.invitee) {
      return Error("relay invite: the invite, its link and its subject disagree");
    }
    fact.invite = std::move(*invite);
    fact.link = std::move(*link);
  }
  return std::optional<Fact>(std::move(fact));
}

bool Merge(ThreadMessage& row, const Fact& news) {
  auto parsed = Parse(row);
  if (!parsed || !*parsed || (*parsed)->relay_id != news.relay_id || (*parsed)->invitee != news.invitee) {
    return false;
  }
  Fact held = std::move(**parsed);
  bool changed = false;
  if (news.owner && KeepNewer(held.owner, *news.owner)) {
    changed = true;
    if (news.invite) { // a renewal: the invite it carries; an end keeps the last one beside it
      held.invite = news.invite;
      held.link = news.link;
    }
  }
  if (news.answer && KeepNewer(held.answer, *news.answer)) {
    changed = true;
  }
  if (!changed) {
    return false;
  }
  row.payload_json = PayloadOf(held);
  SetActions(row, held);
  return true;
}

void TakeIn(ThreadMessage& row) {
  auto parsed = Parse(row);
  if (!parsed || !*parsed) {
    return;
  }
  Fact fact = std::move(**parsed);
  fact.to_us = true;
  row.payload_json = PayloadOf(fact);
  SetActions(row, fact);
}

SystemControlFamily MakeFamily(
    std::function<Roe<void>(const Fact& fact, const std::string& sender, ThreadMessage& message)> on_fact) {
  SystemControlFamily family;
  family.name = kFamily;
  family.owns = [](const ThreadMessage& message) {
    auto parsed = Parse(message);
    return (parsed && parsed->has_value()) || relay_pay_line::Parse(message).has_value();
  };
  // The opening is the chat's line, on the stream; every later state rides the lane.
  family.on_lane = [](const ThreadMessage& message) {
    auto parsed = Parse(message);
    return parsed && parsed->has_value() && !(*parsed)->Opening();
  };
  DeclareKinds(family, {relay_pay_line::kCardControlType, relay_pay_line::kSeenControlType,
                        relay_pay_line::kEndingControlType, relay_pay_line::kStopsControlType, kControlType});
  family.apply = [on_fact = std::move(on_fact)](ThreadMessage& message,
                                                const SystemControlContext& context) -> Roe<void> {
    auto parsed = Parse(message);
    if (!parsed) {
      return parsed.error();
    }
    if (!*parsed) {
      return Error("relay invite: a Local line is never sent"); // the registry refuses it first (MessageSender::NoOne)
    }
    if (!on_fact || context.sender_identity.empty()) {
      return {};
    }
    return on_fact(**parsed, context.sender_identity, message);
  };
  family.line = [](const ThreadMessage& message, const SystemControlLabels& labels) { return Line(message, labels); };
  return family;
}

std::optional<std::string> Line(const ThreadMessage& message, const SystemControlLabels& labels) {
  const auto label = [&labels](const std::string& account) {
    const std::string name = labels.peer ? labels.peer(account) : std::string();
    return name.empty() ? account : name;
  };
  if (const auto pay = relay_pay_line::Parse(message)) {
    return relay_pay_line::Line(message, label(pay->owner));
  }
  auto parsed = Parse(message);
  if (!parsed || !*parsed) {
    return std::nullopt;
  }
  const Fact& fact = **parsed;
  const bool ended = fact.owner && !fact.Live();
  const bool joined = fact.answer && fact.answer->state == kAccepted;
  const bool declined = fact.answer && fact.answer->state == kDeclined;
  if (!fact.to_us) {
    const TextArgs name = {{"name", label(fact.invitee)}};
    if (ended) {
      return Localized("node_invite.sent_ended", name);
    }
    if (joined) {
      return Localized("node_invite.sent_joined", name);
    }
    if (declined) {
      return Localized("node_invite.sent_declined", name);
    }
    return Localized("node_invite.sent", name);
  }
  const std::string owner = fact.invite ? fact.invite->provider : std::string();
  const TextArgs name = {{"name", owner.empty() ? std::string() : label(owner)}};
  if (ended) {
    return Localized("node_invite.ended", name);
  }
  if (joined) {
    return Localized("node_invite.joined", name);
  }
  if (declined) {
    return Localized("node_invite.declined", name);
  }
  return Localized("node_invite.received", name);
}

} // namespace relay_invite
} // namespace pp::delivery
