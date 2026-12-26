#pragma once

#include "delivery/OurNodeRelays.h"

#include "core/net/RelayAudience.h"
#include "core/net/RelayOfferMarks.h"
#include "core/net/RelayPayment.h"
#include "core/net/RelayTransport.h"
#include "core/net/certificate/NodeRelayRecords.h"
#include "core/net/certificate/RelayOwnership.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** Where a node relay's calls go: its transport and the audience they are signed for, held through the call. */
struct NodeRelayReach {
  std::shared_ptr<IRelayTransport> transport;
  std::shared_ptr<IRelayAudience> audience;
};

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
   * The relay says its owner revoked us (`"membership": "revoked"`, any outcome): Ports::revoked was told, and nothing
   * else of the answer is acted on (no request, no registration).
   */
  bool revoked = false;
};

/**
 * Paying a node relay (PAYMENT.md, NODE_RELAY_RECORDS.md § Offer): its owner's offers, the owner's `offer-set`, an
 * account's quote and its status. What signs and what is checked stays here: the account key signs, the owner's key
 * checks the offers, the kept invite goes with a quote, and a quote is checked against the offer before a payment
 * request is made from it. Credited, or admitted on what is seen, our registration there is due at once.
 *
 * The calls block (Amp): a worker. Any thread.
 */
class NodeRelayPayments {
public:
  struct Ports {
    /** Our Account ID ("": none yet). */
    std::function<std::string()> account_id;
    /** Our account's signing key, typed standard base64 (`pay-quote`'s `public_key`; our own offers' key). */
    std::function<Roe<std::string>()> account_key;
    /** Another account's signing key, typed standard base64, as kept from its card; none when not known. */
    std::function<std::optional<std::string>(const std::string& account)> owner_key;
    /** Signs with our account key: an offer, a quote call. */
    ProviderBytesSigner sign;
    /** The relay `relay_id` reached now: ours, or the one a pending invite names. None: not reached (no mesh). */
    std::function<std::optional<NodeRelayReach>(const RelayId& relay_id)> reach;
    /** Our relay `relay_id` was paid for (credited, or admitted on what is seen): register on it now. */
    std::function<void(const RelayId& relay_id)> paid;
    /**
     * The relay `relay_id` says its owner revoked us (`"membership": "revoked"` on a quote or status answer): stop using
     * it at once, as for a provider's `receipt_revoked`.
     */
    std::function<void(const RelayId& relay_id)> revoked;
    /** Unix ms; none: the wall clock. */
    std::function<int64_t()> now_ms;
  };

  /** `marks`: the newest offer seen of each relay; with `store`, it outlives this. */
  NodeRelayPayments(OurNodeRelaysStore& store, RelayOfferMarks& marks, Ports ports);

  /**
   * The relay's `offers` answer as a whole (pp-specs contracts/relay/NODE_RELAY_RECORDS.md § What the relay says of
   * itself): the offers it serves, each checked under its owner's key (one that fails is left out), and the relay's own
   * word beside them: the ledger networks it can read, the limits it enforces (the store's with it, when on), and the
   * provider's end notice when one checks. A relay from before those keys answers with the offers alone. An offer older
   * than one this device saw is not among the offers: `older_than_seen` names whom it was for. That is neither free nor
   * a price to pay.
   */
  Roe<RelayOffersAnswer> OffersAnswer(const RelayId& relay_id);
  /** OffersAnswer's offers alone; kOfferNotCurrent when one is older than one seen. Deprecated: use OffersAnswer. */
  Roe<std::vector<RelayOffer>> Offers(const RelayId& relay_id);
  /**
   * Our relay's new offer: `terms` (who, limits, price per period) as ours for `relay_id`, issued now, with `pay_to`
   * where a price is paid, signed (SignRelayOffer) and sent as `offer-set`. The relay's refusal comes back as its
   * outcome: kPaymentUnavailable when it cannot read the ledger network `pay_to` names. An error for a relay that is
   * not ours, an offer that cannot be signed (a price with nowhere to pay it), or no answer.
   */
  Roe<RelayOfferSetResult> SetOfferResult(const RelayId& relay_id, RelayOffer terms,
                                          const std::optional<RelayPayTo>& pay_to);
  /**
   * SetOfferResult's outcome alone. Deprecated: use SetOfferResult, whose refusal for limits above the relay's carries
   * the relay's limits (NODE_RELAY_RECORDS.md § Giving a relay its offer).
   */
  Roe<RelayOfferSetOutcome> SetOffer(const RelayId& relay_id, RelayOffer terms,
                                     const std::optional<RelayPayTo>& pay_to);
  /**
   * Our relay's end notice (NODE_RELAY_RECORDS.md § The end notice): the relay stops at `ends_at_ms` (Unix ms; 0
   * withdraws an earlier notice), issued now, signed with our account key (SignRelayEndNotice) and sent as `end-set`.
   * The relay serves it in `offers`' answer, so its friends' apps say when it stops. The relay's refusal is the outcome
   * (kRefused: not newer than the one it holds, or ending inside its grace period). An error for a relay that is not
   * ours, a negative date, or no answer.
   */
  Roe<RelayEndSetOutcome> SetEnd(const RelayId& relay_id, int64_t ends_at_ms);
  /**
   * A quote for `periods` (1 to kMaxRelayPayPeriods) of the relay's offer to friends. A quote that does not match the
   * offer is asked for again once, after the offer is read again; one that still does not match is an error. None is
   * asked for when the offer served is older than one seen (kOfferNotCurrent).
   */
  Roe<NodeRelayPayment> Quote(const RelayId& relay_id, uint64_t periods);
  /** The account's newest quote there, or none: shown as it is, offered for payment only when it matches the offer. */
  Roe<NodeRelayPayment> Status(const RelayId& relay_id);

  /** A quote that differs from the owner's offer: not shown, not paid. */
  static constexpr char kQuoteMismatch[] = "relay_quote_mismatch";
  /** The relay serves an older offer than one this device saw: not its owner's present terms, and nothing to pay. */
  static constexpr char kOfferNotCurrent[] = "relay_offer_not_current";

private:
  struct Relay {
    std::string owner;
    std::optional<Object> invite;
  };
  Roe<Relay> Find(const RelayId& relay_id) const;
  Roe<NodeRelayReach> Reach(const RelayId& relay_id) const;
  Roe<RelayOffersAnswer> ReadOffers(const RelayId& relay_id, const NodeRelayReach& reach,
                                    const std::string& owner) const;
  /** The owner's offer to friends, as served. */
  struct ForFriends {
    /** None, and not `not_current`: the relay is free. */
    std::optional<RelayOffer> offer;
    /** The one served is older than one seen. */
    bool not_current = false;
  };
  Roe<ForFriends> FriendsOffer(const RelayId& relay_id, const NodeRelayReach& reach, const std::string& owner) const;
  Roe<RelayPayQuoteResult> Ask(const NodeRelayReach& reach, uint64_t periods,
                               const std::optional<Object>& invite) const;
  /** The checked answer, its request; `paid` or `revoked` when it says so. */
  NodeRelayPayment Checked(const RelayId& relay_id, const RelayPayQuoteResult& answer, const ForFriends& friends) const;
  int64_t Now() const;

  OurNodeRelaysStore& store_;
  RelayOfferMarks& marks_;
  Ports ports_;
};

} // namespace pp::delivery
