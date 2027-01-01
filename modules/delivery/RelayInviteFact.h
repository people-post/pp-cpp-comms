#pragma once

#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/NodeRelayLines.h"
#include "delivery/types/SystemControl.h"

#include "core/net/RelayLink.h"
#include "core/net/certificate/NodeRelayRecords.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * An invite to a node relay (docs/architecture/MESSAGE_CATEGORIES.md; its wire, docs/contracts/NODE_INVITE.md): one
 * opening, a line in the 1:1 chat between the relay's owner and the invitee, on the chat stream with a fallback text an
 * older app shows. Nothing else travels between the apps: the relay holds membership (pp-specs NODE_RELAY_RECORDS.md
 * § Membership). Stale-safe (MessageKind::stale): a Join asks the relay, which refuses an invite it no longer takes.
 * What became of the invite is each device's own mark on its line (LineState), never sent. The row holds data only
 * (ReadNodeRelayLine, types/NodeRelayLines.h); the app words it.
 *
 * The family also owns the node relay's Local lines in the invitee's chat with its owner (RelayPayLines.h).
 */
namespace relay_invite {

inline constexpr const char kFamily[] = "node_invite";
inline constexpr const char* kControlType = node_relay_line::kInviteControlType;

/** The chat actions on the invitee's line (`TranscriptChatAction::payload`'s `type`, with `relay_id`). */
inline constexpr const char* kJoinActionType = node_relay_line::kJoinActionType;
inline constexpr const char* kNotNowActionType = node_relay_line::kNotNowActionType;

/** What a line shows: this device's mark, kept in its stored row only (ReadNodeRelayLine reads it). */
using LineState = NodeInviteLineState;

/** An opening, read; or a stored row's, with this device's marks. */
struct Opening {
  RelayId relay_id;
  std::string invitee;
  /** The invite as read (RelayInviteFromJson); its signature is the receiver's to check. None: `newer_format`. */
  std::optional<RelayInvite> invite;
  /** Where the relay is (pp-specs LINK.md); its relay id is the invite's. */
  NodeRelayLink link;
  /** An invite this app cannot read (a newer version or algorithm). */
  bool newer_format = false;
  /** A stored row: the invite came to us (the invitee's row); otherwise ours (the owner's). */
  bool to_us = false;
  LineState state = LineState::Waiting;

  bool operator==(const Opening&) const = default;
};

/** The opening: `invite` with the relay's `link` (the link's relay id must be the invite's). */
Roe<ThreadMessage> BuildOpening(const RelayInvite& invite, const NodeRelayLink& link);
/**
 * The opening `message` is; nullopt when it is none (another message, or a later state an app of v0.46.0 sends: no
 * longer read); an error when it is a broken one.
 */
Roe<std::optional<Opening>> Parse(const ThreadMessage& message);

/** Marks a received row ours to answer (`to_us`), with its chat actions. */
void TakeIn(ThreadMessage& row);
/** The invites of one owner to one account and relay that a word is about, by their `issued_at`. */
struct IssuedSpan {
  /** Only the ones issued later than this; none: every one up to `through`. */
  std::optional<int64_t> after;
  /** That one and the ones before it: what becomes of an invite is no word on a newer one. */
  int64_t through = 0;
  /** The one issued at `through` alone. */
  bool only = false;

  bool Holds(const int64_t issued_at) const {
    return (only ? issued_at == through : issued_at <= through) && (!after || *after < issued_at);
  }
  bool operator==(const IssuedSpan&) const = default;
};

/**
 * Marks the stored row `row` when it is the opening of `relay_id` to `invitee` with an invite in `issued`: whether it
 * changed. An ended one stays ended, but for a line of ours whose own invite (the one `issued` goes through) was joined
 * with: it ended by our clock alone.
 */
bool Mark(ThreadMessage& row, const RelayId& relay_id, const std::string& invitee, const IssuedSpan& issued,
          LineState state);

/**
 * The family: node_invite and the relay's Local lines (refused from a peer: never sent). Its rows hold data, never
 * words (ReadNodeRelayLine): it has no `line`. `on_opening(opening, sender,
 * message)` gets each opening from the envelope's verified sender, with the message as it will be stored (its chat
 * actions are set there). A later state an app of v0.46.0 sends is taken and dropped.
 */
SystemControlFamily MakeFamily(
    std::function<Roe<void>(const Opening& opening, const std::string& sender, ThreadMessage& message)> on_opening);

} // namespace relay_invite
} // namespace pp::delivery
