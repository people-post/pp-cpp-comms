#include "delivery/types/NodeRelayLines.h"

#include "common/ValueJson.h"

#include <array>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

constexpr std::array<std::pair<NodeInviteLineState, std::string_view>, 3> kInviteStates{{
    {NodeInviteLineState::Joined, "joined"},
    {NodeInviteLineState::NotNow, "not_now"},
    {NodeInviteLineState::Ended, "ended"},
}};

constexpr std::array<std::pair<NodePayCardState, std::string_view>, 4> kCardStates{{
    {NodePayCardState::Pending, "pending"},
    {NodePayCardState::Seen, "seen"},
    {NodePayCardState::Credited, "credited"},
    {NodePayCardState::Expired, "expired"},
}};

std::optional<NodeRelayLineKind> KindOf(const std::string& control_type) {
  using namespace node_relay_line;
  if (control_type == kInviteControlType) {
    return NodeRelayLineKind::Invite;
  }
  if (control_type == kPayCardControlType) {
    return NodeRelayLineKind::PayCard;
  }
  if (control_type == kPaySeenControlType) {
    return NodeRelayLineKind::PaySeen;
  }
  if (control_type == kPayEndingControlType) {
    return NodeRelayLineKind::PayEnding;
  }
  if (control_type == kNodeStopsControlType) {
    return NodeRelayLineKind::NodeStops;
  }
  return std::nullopt;
}

} // namespace

std::string_view NodeInviteLineStateName(const NodeInviteLineState state) {
  for (const auto& [value, name] : kInviteStates) {
    if (value == state) {
      return name;
    }
  }
  return {};
}

NodeInviteLineState NodeInviteLineStateFrom(const std::string_view name) {
  for (const auto& [value, known] : kInviteStates) {
    if (known == name) {
      return value;
    }
  }
  return NodeInviteLineState::Waiting;
}

std::string_view NodePayCardStateName(const NodePayCardState state) {
  for (const auto& [value, name] : kCardStates) {
    if (value == state) {
      return name;
    }
  }
  return {};
}

std::optional<NodePayCardState> NodePayCardStateFrom(const std::string_view name) {
  for (const auto& [value, known] : kCardStates) {
    if (known == name) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<NodeRelayLine> ReadNodeRelayLine(const ThreadMessage& row) {
  if (row.content_type != ChatContentType::System) {
    return std::nullopt;
  }
  const auto payload = TryParseObject(row.payload_json);
  if (!payload) {
    return std::nullopt;
  }
  const auto kind = KindOf(payload->getString("control_type").value_or(""));
  const auto detail = kind ? TryParseObject(payload->getString("detail").value_or("")) : std::nullopt;
  if (!detail) {
    return std::nullopt;
  }
  const auto relay_id = RelayId::Parse(detail->getString("relay_id").value_or(""));
  if (!relay_id || relay_id->empty()) {
    return std::nullopt;
  }
  NodeRelayLine line;
  line.kind = *kind;
  line.relay_id = *relay_id;
  switch (*kind) {
    case NodeRelayLineKind::Invite: {
      const Object* invite = detail->getObject("invite");
      if (invite == nullptr) {
        return std::nullopt; // a later state an app of v0.46.0 sent: no row of its own
      }
      line.owner = invite->getString("provider").value_or("");
      line.invitee = detail->getString("invitee").value_or("");
      line.invite_expires_at = invite->getIf<int64_t>("expires_at").value_or(0);
      line.to_us = payload->getIf<bool>(node_relay_line::kToUsKey).value_or(false);
      line.invite_state = NodeInviteLineStateFrom(payload->getString(node_relay_line::kLineKey).value_or(""));
      if (line.invitee.empty()) {
        return std::nullopt;
      }
      return line;
    }
    case NodeRelayLineKind::PayCard: {
      const auto state = NodePayCardStateFrom(detail->getString("state").value_or(""));
      if (!state) {
        return std::nullopt;
      }
      line.card_state = *state;
      line.reference = detail->getString("reference").value_or("");
      line.amount = detail->getString("amount").value_or("");
      line.received = detail->getString("received").value_or("");
      line.seen = detail->getString("seen").value_or("");
      line.network = detail->getString("network").value_or("");
      line.payable = detail->getIf<bool>("payable").value_or(false);
      break;
    }
    case NodeRelayLineKind::PaySeen:
    case NodeRelayLineKind::PayEnding:
      line.until = detail->getIf<int64_t>("until").value_or(0);
      break;
    case NodeRelayLineKind::NodeStops:
      line.ends_at = detail->getIf<int64_t>("until").value_or(0);
      break;
  }
  line.owner = detail->getString("owner").value_or("");
  return line;
}

} // namespace pp::delivery
