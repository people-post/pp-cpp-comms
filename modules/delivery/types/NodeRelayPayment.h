#pragma once

#include "core/net/RelayPayment.h"
#include "core/net/certificate/NodeRelayRecords.h"

#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * A quote or the status, checked (pp-specs contracts/relay/PAYMENT.md § The quote call): what the app shows, and the
 * payment request a wallet takes, made only from a quote that matches the owner's offer.
 */
struct NodeRelayPayment {
  /** kAnswered: `quote` is the relay's answer. Otherwise the relay refused (invite_required, payment_unavailable, busy). */
  RelayPayQuoteOutcome outcome = RelayPayQuoteOutcome::kAnswered;
  /** As the relay answered, `seen` and `admitted_until` included ("payment seen, you're in" before the credit). */
  RelayPayQuote quote;
  /** The owner's offer to friends it was checked against; none, and not `offer_not_current`: the relay has none (free). */
  std::optional<RelayOffer> offer;
  /**
   * The relay serves an offer to friends older than one this device saw (RelayOfferMarks), so not its owner's present
   * terms: `offer` is none, but the relay is not free. Nothing matches, and nothing is offered for payment.
   */
  bool offer_not_current = false;
  /**
   * The quote matches `offer` (RelayPayQuoteMatchesOffer). A quote is always a matching one; the status may be a quote
   * made under an earlier offer, shown but not offered for payment. False when there is no quote.
   */
  bool matches = false;
  /**
   * The payment request (PayRequestText) for what is left of a pending quote that matches: empty when there is none,
   * and when the transfers received and seen already reach the amount (a person who paid is not asked again).
   */
  std::string request_text;
  /**
   * The relay says its owner revoked us (`"membership": "revoked"`, any outcome): the relay goes from ours at once, and
   * nothing else of the answer is acted on (no request, no registration). Not set for what it says of an earlier
   * registration of ours while we hold an invite we have not registered with: the answer is then as any.
   */
  bool revoked = false;
};

/** Errors of a quote, by their message. It differs from the owner's offer: not shown, not paid. */
inline constexpr char kRelayQuoteMismatch[] = "relay_quote_mismatch";
/** The relay serves an older offer than one this device saw: not its owner's present terms, and nothing to pay. */
inline constexpr char kRelayOfferNotCurrent[] = "relay_offer_not_current";

} // namespace pp::delivery
