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

/** A stored row's marks, beside its detail; never on the wire. */
constexpr char kToUsKey[] = "to_us";
constexpr char kLineKey[] = "line";

const char* StateName(const LineState state) {
  switch (state) {
    case LineState::Joined:
      return "joined";
    case LineState::NotNow:
      return "not_now";
    case LineState::Ended:
      return "ended";
    case LineState::Open:
      break;
  }
  return "";
}

LineState StateFrom(const std::string& name) {
  if (name == "joined") {
    return LineState::Joined;
  }
  if (name == "not_now") {
    return LineState::NotNow;
  }
  return name == "ended" ? LineState::Ended : LineState::Open;
}

TranscriptChatAction Action(const char* type, std::string label, const RelayId& relay_id) {
  Object payload;
  payload.set("type", type);
  payload.set("relay_id", relay_id.ToString());
  return TranscriptChatAction{.label = std::move(label), .message = {}, .payload = DumpJson(payload)};
}

/** `row` (an opening) with `opening`'s marks: its payload's keys and its chat actions. */
void Store(ThreadMessage& row, const Opening& opening) {
  auto payload = TryParseObject(row.payload_json);
  if (!payload) {
    return;
  }
  payload->erase(kToUsKey);
  payload->erase(kLineKey);
  if (opening.to_us) {
    payload->set(kToUsKey, true);
  }
  if (opening.state != LineState::Open) {
    payload->set(kLineKey, StateName(opening.state));
  }
  row.payload_json = DumpJson(*payload);
  row.chat_actions.clear();
  if (opening.to_us && opening.invite && opening.state == LineState::Open) {
    row.chat_actions.push_back(Action(kJoinActionType, Localized("node_invite.action.join"), opening.relay_id));
    row.chat_actions.push_back(Action(kNotNowActionType, Localized("node_invite.action.not_now"), opening.relay_id));
  }
}

} // namespace

Roe<ThreadMessage> BuildOpening(const RelayInvite& invite, const NodeRelayLink& link) {
  if (link.relay_id != invite.relay_id) {
    return Error("relay invite: the link is another relay's");
  }
  auto text = EncodeRelayLink(link);
  if (!text) {
    return text.error();
  }
  Object detail;
  detail.set("relay_id", invite.relay_id.ToString());
  detail.set("invitee", invite.invitee_account_id);
  // As v0.46.0 sent it, which reads an opening by this field: the owner's, issued.
  Object owner;
  owner.set("state", "issued");
  owner.set("version", int64_t{1});
  detail.set("owner", std::move(owner));
  detail.set("invite", RelayInviteToJson(invite));
  detail.set("link", *text);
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

Roe<std::optional<Opening>> Parse(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::System) {
    return std::optional<Opening>{};
  }
  auto payload = TryParseObject(message.payload_json);
  if (!payload || payload->getString("control_type").value_or("") != kControlType) {
    return std::optional<Opening>{};
  }
  auto detail = TryParseObject(payload->getString("detail").value_or(""));
  if (!detail) {
    return Error("relay invite: malformed");
  }
  const Object* invite_json = detail->getObject("invite");
  if (invite_json == nullptr) {
    return std::optional<Opening>{}; // a later state (v0.46.0): the relay holds what it said
  }
  Opening opening;
  opening.to_us = payload->getIf<bool>(kToUsKey).value_or(false);
  opening.state = StateFrom(payload->getString(kLineKey).value_or(""));
  const auto relay_id = RelayId::Parse(detail->getString("relay_id").value_or(""));
  opening.invitee = detail->getString("invitee").value_or("");
  if (!relay_id || relay_id->empty() || opening.invitee.empty()) {
    return Error("relay invite: no relay or invitee");
  }
  opening.relay_id = *relay_id;
  auto invite = RelayInviteFromJson(*invite_json);
  if (!invite) {
    if (!AppError::IsNewerFormat(invite.error())) {
      return invite.error();
    }
    opening.newer_format = true; // a newer app's invite: an opening still, read as none
    return std::optional<Opening>(std::move(opening));
  }
  auto link = FindRelayLink(detail->getString("link").value_or(""));
  if (!link || link->relay_id != invite->relay_id || invite->relay_id != opening.relay_id ||
      invite->invitee_account_id != opening.invitee) {
    return Error("relay invite: the invite, its link and its subject disagree");
  }
  opening.invite = std::move(*invite);
  opening.link = std::move(*link);
  return std::optional<Opening>(std::move(opening));
}

void TakeIn(ThreadMessage& row) {
  auto parsed = Parse(row);
  if (!parsed || !*parsed) {
    return;
  }
  Opening opening = std::move(**parsed);
  opening.to_us = true;
  opening.state = LineState::Open; // marks are this device's: none comes from the sender
  Store(row, opening);
}

bool Mark(ThreadMessage& row, const RelayId& relay_id, const std::string& invitee, const LineState state) {
  auto parsed = Parse(row);
  if (!parsed || !*parsed || (*parsed)->relay_id != relay_id || (*parsed)->invitee != invitee ||
      (*parsed)->state == state) {
    return false;
  }
  Opening opening = std::move(**parsed);
  opening.state = state;
  Store(row, opening);
  return true;
}

SystemControlFamily MakeFamily(
    std::function<Roe<void>(const Opening& opening, const std::string& sender, ThreadMessage& message)> on_opening) {
  SystemControlFamily family;
  family.name = kFamily;
  family.owns = [](const ThreadMessage& message) {
    return ControlTypeOf(message) == kControlType || relay_pay_line::Parse(message).has_value();
  };
  DeclareKinds(family, {relay_pay_line::kCardControlType, relay_pay_line::kSeenControlType,
                        relay_pay_line::kEndingControlType, relay_pay_line::kStopsControlType, kControlType});
  family.apply = [on_opening = std::move(on_opening)](ThreadMessage& message,
                                                      const SystemControlContext& context) -> Roe<void> {
    if (relay_pay_line::Parse(message).has_value()) {
      return Error("relay invite: a Local line is never sent"); // the registry refuses it first (MessageSender::NoOne)
    }
    auto parsed = Parse(message);
    if (!parsed) {
      return parsed.error();
    }
    if (!*parsed || !on_opening || context.sender_identity.empty()) {
      return {};
    }
    return on_opening(**parsed, context.sender_identity, message);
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
  const Opening& opening = **parsed;
  if (!opening.to_us) {
    const TextArgs name = {{"name", label(opening.invitee)}};
    switch (opening.state) {
      case LineState::Ended:
        return Localized("node_invite.sent_ended", name);
      case LineState::Joined:
        return Localized("node_invite.sent_joined", name);
      case LineState::NotNow: // never the owner's
      case LineState::Open:
        break;
    }
    return Localized("node_invite.sent", name);
  }
  const std::string owner = opening.invite ? opening.invite->provider : std::string();
  const TextArgs name = {{"name", owner.empty() ? std::string() : label(owner)}};
  switch (opening.state) {
    case LineState::Ended:
      return Localized("node_invite.ended", name);
    case LineState::Joined:
      return Localized("node_invite.joined", name);
    case LineState::NotNow:
      return Localized("node_invite.declined", name);
    case LineState::Open:
      break;
  }
  return Localized("node_invite.received", name);
}

} // namespace relay_invite
} // namespace pp::delivery
