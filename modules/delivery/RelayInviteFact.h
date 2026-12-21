#pragma once

#include "delivery/types/FactField.h"
#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/SystemControl.h"

#include "core/net/RelayLink.h"
#include "core/net/certificate/NodeRelayRecords.h"

#include "common/Error.h"

#include <functional>
#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * An invite to a node relay: one state Fact (docs/architecture/MESSAGE_CATEGORIES.md; its wire,
 * docs/contracts/RELAY_INVITE.md). Its subject is the relay and the invitee; it has two authors' fields, each with its
 * own version (FactField):
 *
 * - the owner's: `issued`, `renewed` (each with the signed invite and the relay's link), `ended`, `revoked`;
 * - the invitee's (`answer`): `accepted`, `declined`.
 *
 * The first state (`issued`) is a line in the 1:1 chat: it rides the chat stream with a fallback text an older app
 * shows, and the invitee's line offers Join / Not now. Every later state has no line: it rides the control lane, kept
 * the relay's full window, to the devices whose card shows the node-relay invites feature (kNodeRelayInvitesFeature),
 * and fills the kept invite (ReceivedInvite, IssuedInvite). Stale-safe (MessageKind::stale): a device that missed a
 * later state learns it from the relay, which refuses an ended or revoked invite.
 *
 * The family also owns the node relay's Local lines in the invitee's chat with its owner (RelayPayLines.h).
 */
namespace relay_invite {

inline constexpr const char kFamily[] = "relay_invite";
inline constexpr const char kControlType[] = "relay_invite";

/** The owner's states. */
inline constexpr const char kIssued[] = "issued";
inline constexpr const char kRenewed[] = "renewed";
inline constexpr const char kEnded[] = "ended";
inline constexpr const char kRevoked[] = "revoked";
/** The invitee's. */
inline constexpr const char kAccepted[] = "accepted";
inline constexpr const char kDeclined[] = "declined";

/** The chat actions on the invitee's line (`TranscriptChatAction::payload`'s `type`, with `relay_id`). */
inline constexpr const char kJoinActionType[] = "accept_relay_invite";
inline constexpr const char kNotNowActionType[] = "decline_relay_invite";

/** One relay_invite message, read; or a stored row's whole state. */
struct Fact {
  RelayId relay_id;
  std::string invitee;
  /** The owner's field. */
  std::optional<FactField> owner;
  /** Issued, renewed: the invite as read (RelayInviteFromJson); its signature is the receiver's to check. */
  std::optional<RelayInvite> invite;
  /** Issued, renewed: where the relay is (pp-specs LINK.md); its relay id is the invite's. */
  NodeRelayLink link;
  /** An invite this app cannot read (a newer version or algorithm): no `invite`. */
  bool newer_format = false;
  /** The invitee's field. */
  std::optional<FactField> answer;
  /** A stored row: the invite came to us (the invitee's row); otherwise ours (the owner's, or its copy). */
  bool to_us = false;

  /** The owner's field says the invite holds (issued or renewed). */
  bool Live() const;
  /** The first state: the line in the chat. */
  bool Opening() const;
};

/** The owner's issued or renewed state: `invite` with the relay's `link` (the link's relay id must be the invite's). */
Roe<ThreadMessage> BuildOwner(const RelayInvite& invite, const NodeRelayLink& link, const FactField& owner);
/** The owner's ended or revoked state. */
Roe<ThreadMessage> BuildOwnerEnd(const RelayId& relay_id, const std::string& invitee, const FactField& owner);
/** The invitee's answer. */
Roe<ThreadMessage> BuildAnswer(const RelayId& relay_id, const std::string& invitee, const FactField& answer);
/** The message `message` is; nullopt when it is no relay_invite; an error when it is a broken one. */
Roe<std::optional<Fact>> Parse(const ThreadMessage& message);

/**
 * Takes `news` (another state of the same subject) into the stored row `row`: each field kept at its higher version
 * (KeepNewer), the chat actions redone (Join / Not now while the invitee's row is live and unanswered). Whether the
 * row changed.
 */
bool Merge(ThreadMessage& row, const Fact& news);
/** Marks a received row ours to answer (`to_us`), with its chat actions. */
void TakeIn(ThreadMessage& row);

/**
 * The family: relay_invite and the relay's Local lines (refused from a peer: never sent). `on_fact(fact, sender,
 * message)` gets each relay_invite from the envelope's verified sender; the message as it will be stored when it is
 * the opening (its chat actions are set there).
 */
SystemControlFamily MakeFamily(
    std::function<Roe<void>(const Fact& fact, const std::string& sender, ThreadMessage& message)> on_fact);

/**
 * A row's line, names from `labels`: text keys `node_invite.sent`, `.sent_joined`, `.sent_declined`, `.sent_ended`
 * (the owner's; {name} the invitee) and `node_invite.received`, `.joined`, `.declined`, `.ended` (the invitee's; {name}
 * the owner). The Local lines' are RelayPayLines.h's. None for another message.
 */
std::optional<std::string> Line(const ThreadMessage& message, const SystemControlLabels& labels);

} // namespace relay_invite
} // namespace pp::delivery
