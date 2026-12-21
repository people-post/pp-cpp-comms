#pragma once

#include "delivery/types/MessageRecordTypes.h"

#include "core/net/RelayPayment.h"
#include "core/net/certificate/NodeRelayRecords.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * A node relay's Local lines in the invitee's 1:1 chat with its owner (MessageCategory::LocalLine, scope Account): what
 * paying for it came to, kept and never sent. Each is derived from a read of the relay (the pay status, a quote, the
 * offers) — the same answer for every device of the account — and has a deterministic id (LocalLineId), so a device
 * writes a line only when its read finds a fact the chat does not hold yet, and two devices write the same line:
 *
 * - the payment card (`relay_pay_card`, one per quote): its amount and state, with Pay… while something is left to
 *   pay; updated in place as its state moves;
 * - "Payment seen · yours until …" (`relay_pay_seen`, one per date): the paid or admitted time;
 * - "Paid time ends in N days" (`relay_pay_ending`, one per paid time, with Pay…): less than kEndingNoticeMs is left; it
 *   stores the end, and the view counts N;
 * - "<owner>'s node stops on …" (`relay_node_stops`, one per date): the owner's end notice, as the relay serves it.
 *
 * The relay_invite family owns them (RelayInviteFact.h): their lines, and their refusal should a peer send one.
 */
namespace relay_pay_line {

inline constexpr const char kCardControlType[] = "relay_pay_card";
inline constexpr const char kSeenControlType[] = "relay_pay_seen";
inline constexpr const char kEndingControlType[] = "relay_pay_ending";
inline constexpr const char kStopsControlType[] = "relay_node_stops";
/** The Pay… chat action (`TranscriptChatAction::payload`'s `type`, with `relay_id`): the app's pay screen opens. */
inline constexpr const char kPayActionType[] = "pay_node_relay";
/** "Paid time ends in N days" once less than this is left of it. */
inline constexpr int64_t kEndingNoticeMs = 7LL * 24 * 60 * 60 * 1000;

enum class Kind { Card, Seen, Ending, Stops };

/** A Local line, read back. */
struct Parsed {
  Kind kind = Kind::Card;
  RelayId relay_id;
  /** The relay's owner: the chat's peer, named in the line. */
  std::string owner;
  /** Card: the quote's reference. */
  std::string reference;
  /** Card: what it shows, as one string (a change in it updates the card). */
  std::string shows;
  /** Seen: until when; Ending: the paid time it warns of; Stops: when the node stops (Unix ms). */
  int64_t at_ms = 0;
};

/** The quote's state as its card shows it: "pending", "seen" (all of it seen, not final), "credited", "expired". */
std::string CardState(const RelayPayQuote& quote);

/**
 * The lines a read `quote` says (`payable`: a payment request came with it), read at `now_ms`, each with its id: the
 * quote's card; the paid time (credited) or the admission on what is seen, while ahead; the paid time ending, with
 * less than kEndingNoticeMs left. `text` is left to the caller (Line, with the owner's name).
 */
std::vector<ThreadMessage> PayLines(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                    const RelayPayQuote& quote, bool payable, int64_t now_ms);
/** The owner's end notice (an offers read) as its line; none when there is none or it was withdrawn. */
std::optional<ThreadMessage> StopsLine(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                       const std::optional<RelayEndNotice>& end, int64_t now_ms);
/** `kept` (the stored line of `line`'s id) already shows what `line` shows. */
bool ShowsTheSame(const ThreadMessage& kept, const ThreadMessage& line);

/** The Local line `message` is; none for any other message. */
std::optional<Parsed> Parse(const ThreadMessage& message);
/**
 * Its line, `owner_label` naming the owner: text keys `node_pay.card.<CardState>` ({amount}, {network}, {name}),
 * `node_pay.seen` ({until}, {until_ms}), `node_pay.ending` ({until}, {until_ms}: the view counts the days left),
 * `node_pay.node_stops` ({name}, {on}, {on_ms}). A date is the UTC day, YYYY-MM-DD; `_ms` its Unix ms, for an app that
 * words dates itself.
 */
std::optional<std::string> Line(const ThreadMessage& message, const std::string& owner_label);

/** The UTC day of `ms`, YYYY-MM-DD. */
std::string UtcDay(int64_t ms);

} // namespace relay_pay_line
} // namespace pp::delivery
