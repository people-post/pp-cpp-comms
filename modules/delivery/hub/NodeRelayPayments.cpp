#include "delivery/hub/NodeRelayPayments.h"

#include "core/error/AppError.h"
#include "core/payment/codec/PayRequest.h"

#include "common/Logger.h"
#include "common/Utilities.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

NodeRelayPayments::NodeRelayPayments(OurNodeRelaysStore& store, RelayOfferMarks& marks, Ports ports)
    : store_(store), marks_(marks), ports_(std::move(ports)) {}

int64_t NodeRelayPayments::Now() const {
  return ports_.now_ms ? ports_.now_ms() : util::NowUnixMs();
}

Roe<NodeRelayPayments::Relay> NodeRelayPayments::Find(const RelayId& relay_id) const {
  const OurNodeRelaysList list = store_.List();
  Relay relay;
  const ReceivedInvite* invite = list.InviteTo(relay_id);
  if (const OurNodeRelay* listed = list.Find(relay_id)) {
    relay.owner = listed->owner;
  } else if (invite != nullptr) {
    relay.owner = invite->invite.provider; // invited, not added yet
  } else {
    return Error("node relay: not one of ours, and no invite to it");
  }
  if (relay.owner.empty()) {
    return Error("node relay: its certificate names no owner");
  }
  if (invite != nullptr) {
    relay.invite = RelayInviteToJson(invite->invite); // what admits us there until we are registered
  }
  return relay;
}

Roe<NodeRelayReach> NodeRelayPayments::Reach(const RelayId& relay_id) const {
  auto reach = ports_.reach ? ports_.reach(relay_id) : std::nullopt;
  if (!reach || !reach->transport || !reach->audience) {
    return AppError::Network(Err::Network::Unreachable, "the node relay is not reached now");
  }
  return *reach;
}

Roe<RelayOffersAnswer> NodeRelayPayments::ReadOffers(const RelayId& relay_id, const NodeRelayReach& reach,
                                                     const std::string& owner) const {
  const std::string ours = ports_.account_id ? ports_.account_id() : std::string();
  std::optional<std::string> key;
  if (!ours.empty() && owner == ours) {
    auto own = ports_.account_key ? ports_.account_key() : Roe<std::string>(Error("node relay: no account key"));
    if (!own) {
      return own.error();
    }
    key = *own;
  } else if (ports_.owner_key) {
    key = ports_.owner_key(owner);
  }
  if (!key || key->empty()) {
    return Error("node relay: its owner's key is not known");
  }
  return RelayPaymentClient(reach.transport, reach.audience).OffersAnswer(relay_id, owner, *key, marks_);
}

Roe<NodeRelayPayments::ForFriends> NodeRelayPayments::FriendsOffer(const RelayId& relay_id, const NodeRelayReach& reach,
                                                                   const std::string& owner) const {
  auto answer = ReadOffers(relay_id, reach, owner);
  if (!answer) {
    return answer.error();
  }
  for (const RelayOffer& offer : answer->offers) {
    if (offer.who == RelayOfferWho::Friends) {
      return ForFriends{.offer = offer};
    }
  }
  const std::vector<RelayOfferWho>& older = answer->older_than_seen;
  return ForFriends{.not_current = std::find(older.begin(), older.end(), RelayOfferWho::Friends) != older.end()};
}

Roe<RelayOffersAnswer> NodeRelayPayments::OffersAnswer(const RelayId& relay_id) {
  auto relay = Find(relay_id);
  if (!relay) {
    return relay.error();
  }
  auto reach = Reach(relay_id);
  if (!reach) {
    return reach.error();
  }
  return ReadOffers(relay_id, *reach, relay->owner);
}

Roe<std::vector<RelayOffer>> NodeRelayPayments::Offers(const RelayId& relay_id) {
  auto answer = OffersAnswer(relay_id);
  if (!answer) {
    return answer.error();
  }
  if (!answer->older_than_seen.empty()) {
    return Error(kOfferNotCurrent); // a list without it would read as no price
  }
  return std::move(answer->offers);
}

Roe<RelayOfferSetOutcome> NodeRelayPayments::SetOffer(const RelayId& relay_id, RelayOffer terms,
                                                      const std::optional<RelayPayTo>& pay_to) {
  auto result = SetOfferResult(relay_id, std::move(terms), pay_to);
  if (!result) {
    return result.error();
  }
  return result->outcome;
}

Roe<RelayOfferSetResult> NodeRelayPayments::SetOfferResult(const RelayId& relay_id, RelayOffer terms,
                                                           const std::optional<RelayPayTo>& pay_to) {
  const std::string ours = ports_.account_id ? ports_.account_id() : std::string();
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* relay = list.Find(relay_id);
  if (ours.empty() || relay == nullptr || relay->owner != ours) {
    return Error("node relay: an offer is its owner's, and this relay is not ours");
  }
  if (!ports_.sign) {
    return Error("node relay: no account to sign the offer");
  }
  auto reach = Reach(relay_id);
  if (!reach) {
    return reach.error();
  }
  terms.provider = ours;
  terms.relay_id = relay_id;
  terms.issued_at = Now(); // a new record needs a later issued_at than the one the relay holds
  terms.signature.clear();
  if (pay_to) {
    auto ext = WithRelayPayTo(terms.ext, *pay_to);
    if (!ext) {
      return ext.error();
    }
    terms.ext = std::move(*ext);
  }
  auto offer = SignRelayOffer(std::move(terms), ports_.sign);
  if (!offer) {
    return offer.error();
  }
  auto result = RelayPaymentClient(reach->transport, reach->audience).OfferSet(*offer);
  if (result && result->outcome == RelayOfferSetOutcome::kTaken) {
    marks_.Note({*offer}); // our own word: an older one of ours is not current from now on
  }
  return result;
}

Roe<RelayEndSetOutcome> NodeRelayPayments::SetEnd(const RelayId& relay_id, const int64_t ends_at_ms) {
  const std::string ours = ports_.account_id ? ports_.account_id() : std::string();
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* relay = list.Find(relay_id);
  if (ours.empty() || relay == nullptr || relay->owner != ours) {
    return Error("node relay: an end notice is its owner's, and this relay is not ours");
  }
  if (ends_at_ms < 0) {
    return Error("node relay: an end date before 1970");
  }
  if (!ports_.sign) {
    return Error("node relay: no account to sign the end notice");
  }
  auto reach = Reach(relay_id);
  if (!reach) {
    return reach.error();
  }
  auto notice = SignRelayEndNotice(
      RelayEndNotice{.provider = ours, .relay_id = relay_id, .issued_at = Now(), .ends_at = ends_at_ms}, ports_.sign);
  if (!notice) {
    return notice.error();
  }
  return RelayPaymentClient(reach->transport, reach->audience).SetEnd(*notice);
}

Roe<RelayPayQuoteResult> NodeRelayPayments::Ask(const NodeRelayReach& reach, const uint64_t periods,
                                                const std::optional<Object>& invite) const {
  if (!ports_.account_key || !ports_.sign) {
    return Error("node relay: no account to ask for a quote");
  }
  auto key = ports_.account_key();
  if (!key) {
    return key.error();
  }
  const RelayAuthSigner sign = [sign = ports_.sign](const std::vector<uint8_t>& bytes) { return sign(bytes); };
  RelayPaymentClient client(reach.transport, reach.audience);
  return periods == 0 ? client.QuoteStatus(*key, invite, sign, Now())
                      : client.Quote(*key, periods, invite, sign, Now());
}

NodeRelayPayment NodeRelayPayments::Checked(const RelayId& relay_id, const RelayPayQuoteResult& answer,
                                            const ForFriends& friends) const {
  const std::optional<RelayOffer>& offer = friends.offer;
  NodeRelayPayment payment{
      .outcome = answer.outcome, .quote = answer.quote, .offer = offer, .offer_not_current = friends.not_current};
  if (answer.membership == RelayMembership::kRevoked) {
    payment.revoked = true;
    if (ports_.revoked) {
      ports_.revoked(relay_id); // the owner revoked us: the relay goes at once
    }
    return payment;
  }
  if (answer.outcome != RelayPayQuoteOutcome::kAnswered) {
    return payment;
  }
  const RelayPayQuote& quote = answer.quote;
  payment.matches = quote.HasQuote() && offer && RelayPayQuoteMatchesOffer(quote, *offer);
  if (payment.matches && quote.state == RelayPayState::kPending) {
    if (auto request = PayRequestForQuote(quote, *offer)) {
      payment.request_text = PayRequestText(*request);
    } // else nothing is left to pay: what was received and seen reaches the amount
  }
  const bool credited = quote.state == RelayPayState::kCredited;
  const bool admitted = quote.admitted_until > Now();
  if ((credited || admitted) && ports_.paid && store_.List().Find(relay_id) != nullptr) {
    ports_.paid(relay_id); // our registration there need not wait for its backoff
  }
  return payment;
}

Roe<NodeRelayPayment> NodeRelayPayments::Quote(const RelayId& relay_id, const uint64_t periods) {
  if (periods == 0 || periods > kMaxRelayPayPeriods) {
    return Error("a quote buys 1 to " + std::to_string(kMaxRelayPayPeriods) + " periods");
  }
  auto relay = Find(relay_id);
  if (!relay) {
    return relay.error();
  }
  auto reach = Reach(relay_id);
  if (!reach) {
    return reach.error();
  }
  // PAYMENT.md: a quote that differs is checked once more against the offer read again, then not shown.
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto offer = FriendsOffer(relay_id, *reach, relay->owner);
    if (!offer) {
      return offer.error();
    }
    if (offer->not_current) {
      logging::getLogger("NodeRelays").warning << "the node relay serves an older offer than one seen: no quote";
      return Error(kOfferNotCurrent);
    }
    auto answer = Ask(*reach, periods, relay->invite);
    if (!answer) {
      return answer.error();
    }
    NodeRelayPayment payment = Checked(relay_id, *answer, *offer);
    if (payment.revoked || payment.outcome != RelayPayQuoteOutcome::kAnswered || !payment.quote.HasQuote() ||
        payment.matches) {
      return payment;
    }
    logging::getLogger("NodeRelays").warning << "node relay quote does not match its owner's offer"
                                             << (attempt == 0 ? ": reading the offer again" : ": not shown");
  }
  return Error(kQuoteMismatch);
}

Roe<NodeRelayPayment> NodeRelayPayments::Status(const RelayId& relay_id) {
  auto relay = Find(relay_id);
  if (!relay) {
    return relay.error();
  }
  auto reach = Reach(relay_id);
  if (!reach) {
    return reach.error();
  }
  auto offer = FriendsOffer(relay_id, *reach, relay->owner);
  if (!offer) {
    return offer.error();
  }
  auto answer = Ask(*reach, 0, relay->invite);
  if (!answer) {
    return answer.error();
  }
  return Checked(relay_id, *answer, *offer);
}

} // namespace pp::delivery
