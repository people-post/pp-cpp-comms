#pragma once

#include "delivery/types/MessageRecordTypes.h"

#include "core/crypto/RelayId.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * A node relay's rows in a 1:1 chat (docs/contracts/NODE_INVITE.md), as data: the invite's opening between the relay's
 * owner and an invitee, and the invitee's Local pay lines in its chat with the owner. The rows hold data, never words:
 * the app words them in its own language, dates included (all UTC Unix ms here).
 */
namespace node_relay_line {

/** The rows' `control_type`s. */
inline constexpr char kInviteControlType[] = "node_invite";
inline constexpr char kPayCardControlType[] = "relay_pay_card";
inline constexpr char kPaySeenControlType[] = "relay_pay_seen";
inline constexpr char kPayEndingControlType[] = "relay_pay_ending";
inline constexpr char kNodeStopsControlType[] = "relay_node_stops";

/** The rows' chat actions (`TranscriptChatAction::payload`'s `type`, with `relay_id`); their labels are the app's. */
inline constexpr char kJoinActionType[] = "accept_node_invite";
inline constexpr char kNotNowActionType[] = "decline_node_invite";
inline constexpr char kPayActionType[] = "pay_node_relay";

/** A stored opening's device-local keys beside its wire fields (never sent). */
inline constexpr char kToUsKey[] = "to_us";
inline constexpr char kLineKey[] = "line";

} // namespace node_relay_line

enum class NodeRelayLineKind : uint8_t {
  /** The invite's opening (node_invite). */
  Invite,
  /** A quote's payment card (relay_pay_card): its state moves in place. */
  PayCard,
  /** Payment seen: the paid or admitted time runs to `until` (relay_pay_seen). */
  PaySeen,
  /** The paid time ends at `until`, less than 7 days away when written (relay_pay_ending). */
  PayEnding,
  /** The owner's node stops at `ends_at` (relay_node_stops). */
  NodeStops,
};

/** What this device knows of an invite (its own mark; the owner's line never reads NotNow). */
enum class NodeInviteLineState : uint8_t {
  /** The owner's: not joined yet; the invitee's: Join / Not now are offered. */
  Waiting,
  /** The owner's relay knows the invitee (it registered); the invitee joined on this device. */
  Joined,
  /** The invitee chose Not now on this device (nobody told). */
  NotNow,
  /** Revoked, ran out unjoined, or the relay no longer takes it. */
  Ended,
};

/** A payment card's state. */
enum class NodePayCardState : uint8_t {
  /** Not paid in full. */
  Pending,
  /** All of it seen on the network, not final yet. */
  Seen,
  /** Paid in full: the paid time moved forward. */
  Credited,
  /** Ended unpaid. */
  Expired,
};

/** A node relay's row, read. Fields that do not belong to its kind are left empty. */
struct NodeRelayLine {
  NodeRelayLineKind kind = NodeRelayLineKind::Invite;
  RelayId relay_id;
  /** The relay's owner account (an invite's provider; a pay line's chat peer). */
  std::string owner;

  /** Invite: the invitee account. */
  std::string invitee;
  /** Invite: we are the invitee (Join / Not now are ours to answer while Waiting); else we sent it. */
  bool to_us = false;
  NodeInviteLineState invite_state = NodeInviteLineState::Waiting;
  /** Invite: when it runs out (UTC Unix ms; 0: an invite this app cannot read, from a newer app). */
  int64_t invite_expires_at = 0;

  /** PayCard: the quote's reference. */
  std::string reference;
  NodePayCardState card_state = NodePayCardState::Pending;
  /** PayCard: the network's smallest units, decimal strings as the quote's; `network` names it. */
  std::string amount;
  std::string received;
  std::string seen;
  std::string network;
  /** PayCard: something is left to pay (the Pay… action). */
  bool payable = false;

  /** PaySeen: the paid or admitted time's end; PayEnding: the paid time's end (UTC Unix ms). */
  int64_t until = 0;
  /** NodeStops: when the owner's node stops (UTC Unix ms). */
  int64_t ends_at = 0;
};

/** The node relay row `row` is; none for any other row, or a broken one. */
std::optional<NodeRelayLine> ReadNodeRelayLine(const ThreadMessage& row);

/** A stored opening's `line` value for `state` ("" for Waiting), and back (an unknown value reads Waiting). */
std::string_view NodeInviteLineStateName(NodeInviteLineState state);
NodeInviteLineState NodeInviteLineStateFrom(std::string_view name);

/** A stored card's `state` value, and back (none: not a card state). */
std::string_view NodePayCardStateName(NodePayCardState state);
std::optional<NodePayCardState> NodePayCardStateFrom(std::string_view name);

} // namespace pp::delivery
