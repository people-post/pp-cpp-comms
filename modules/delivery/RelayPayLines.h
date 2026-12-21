#pragma once

#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/NodeRelayLines.h"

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
 * writes a line only when its read finds a fact the chat does not hold yet, and two devices write the same line. A
 * line holds data only (ReadNodeRelayLine, types/NodeRelayLines.h); the app words it:
 *
 * - the payment card (`relay_pay_card`, one per quote): its amount and state, with Pay… while something is left to
 *   pay; updated in place as its state moves;
 * - payment seen (`relay_pay_seen`, one per date): the paid or admitted time's end;
 * - the paid time ending (`relay_pay_ending`, one per paid time, with Pay…): less than kEndingNoticeMs is left; it
 *   stores the end, and the app counts the days;
 * - the owner's node stopping (`relay_node_stops`, one per date): the owner's end notice, as the relay serves it.
 *
 * The node_invite family owns them (RelayInviteFact.h): their refusal should a peer send one.
 */
namespace relay_pay_line {

inline constexpr const char* kCardControlType = node_relay_line::kPayCardControlType;
inline constexpr const char* kSeenControlType = node_relay_line::kPaySeenControlType;
inline constexpr const char* kEndingControlType = node_relay_line::kPayEndingControlType;
inline constexpr const char* kStopsControlType = node_relay_line::kNodeStopsControlType;
/** The Pay… chat action: the app's pay screen opens. */
inline constexpr const char* kPayActionType = node_relay_line::kPayActionType;
/** The paid time ending is a line once less than this is left of it. */
inline constexpr int64_t kEndingNoticeMs = 7LL * 24 * 60 * 60 * 1000;

/** The quote's state as its card shows it; none for a quote with no card (free, none). */
std::optional<NodePayCardState> CardState(const RelayPayQuote& quote);

/**
 * The lines a read `quote` says (`payable`: a payment request came with it), read at `now_ms`, each with its id: the
 * quote's card; the paid time (credited) or the admission on what is seen, while ahead; the paid time ending, with
 * less than kEndingNoticeMs left.
 */
std::vector<ThreadMessage> PayLines(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                    const RelayPayQuote& quote, bool payable, int64_t now_ms);
/** The owner's end notice (an offers read) as its line; none when there is none or it was withdrawn. */
std::optional<ThreadMessage> StopsLine(const std::string& thread_id, const RelayId& relay_id, const std::string& owner,
                                       const std::optional<RelayEndNotice>& end, int64_t now_ms);
/** `kept` (the stored line of `line`'s id) already shows what `line` shows. */
bool ShowsTheSame(const ThreadMessage& kept, const ThreadMessage& line);
/** `message` is one of these Local lines (by its control type). */
bool IsPayLine(const ThreadMessage& message);

} // namespace relay_pay_line
} // namespace pp::delivery
