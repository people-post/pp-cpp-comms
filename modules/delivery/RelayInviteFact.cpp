#include "delivery/RelayInviteFact.h"

#include "delivery/RelayPayLines.h"
#include "delivery/types/MessageKinds.h"

#include "core/error/AppError.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace relay_invite {

namespace {

TranscriptChatAction Action(const char* type, const RelayId& relay_id) {
  Object payload;
  payload.set("type", type);
  payload.set("relay_id", relay_id.ToString());
  return TranscriptChatAction{.label = {}, .message = {}, .payload = DumpJson(payload)}; // the app labels it
}

/** `row` (an opening) with `opening`'s marks: its payload's keys and its chat actions. */
void Store(ThreadMessage& row, const Opening& opening) {
  auto payload = TryParseObject(row.payload_json);
  if (!payload) {
    return;
  }
  payload->erase(node_relay_line::kToUsKey);
  payload->erase(node_relay_line::kLineKey);
  if (opening.to_us) {
    payload->set(node_relay_line::kToUsKey, true);
  }
  if (opening.state != LineState::Waiting) {
    payload->set(node_relay_line::kLineKey, std::string(NodeInviteLineStateName(opening.state)));
  }
  row.payload_json = DumpJson(*payload);
  row.chat_actions.clear();
  if (opening.to_us && opening.invite && opening.state == LineState::Waiting) {
    row.chat_actions.push_back(Action(kJoinActionType, opening.relay_id));
    row.chat_actions.push_back(Action(kNotNowActionType, opening.relay_id));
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
  opening.to_us = payload->getIf<bool>(node_relay_line::kToUsKey).value_or(false);
  opening.state = NodeInviteLineStateFrom(payload->getString(node_relay_line::kLineKey).value_or(""));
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
  opening.state = LineState::Waiting; // marks are this device's: none comes from the sender
  Store(row, opening);
}

bool Mark(ThreadMessage& row, const RelayId& relay_id, const std::string& invitee, const IssuedSpan& issued,
          const LineState state) {
  auto parsed = Parse(row);
  if (!parsed || !*parsed || (*parsed)->relay_id != relay_id || (*parsed)->invitee != invitee ||
      (*parsed)->state == state || !(*parsed)->invite || !issued.Holds((*parsed)->invite->issued_at)) {
    return false;
  }
  if ((*parsed)->state == LineState::Ended) {
    // Our line ended by the clock; the relay says now that this very invite was joined with.
    const bool joined_after_all =
        state == LineState::Joined && !(*parsed)->to_us && (*parsed)->invite->issued_at == issued.through;
    if (!joined_after_all) {
      return false;
    }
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
    return ControlTypeOf(message) == kControlType || relay_pay_line::IsPayLine(message);
  };
  DeclareKinds(family, {relay_pay_line::kCardControlType, relay_pay_line::kSeenControlType,
                        relay_pay_line::kEndingControlType, relay_pay_line::kStopsControlType, kControlType});
  family.apply = [on_opening = std::move(on_opening)](ThreadMessage& message,
                                                      const SystemControlContext& context) -> Roe<void> {
    if (relay_pay_line::IsPayLine(message)) {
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
  return family;
}

} // namespace relay_invite
} // namespace pp::delivery
