#include "pricing/InitiationOffers.h"

#include "pricing/InitiationPricing.h"
#include "pricing/types/Names.h"

namespace pp::pricing {

Roe<std::optional<InitiationOffer>> InitiationOffers::OfferTo(const std::string& peer) const {
  if (!book_ || book_->IsOpen(peer)) {
    return std::optional<InitiationOffer>{};
  }
  const InitiationPeerBilling billing = book_->Get(peer);
  const int64_t amount = InitiationPricing::DefaultOfferForFloor(billing.floor_minor);
  if (auto payable = InitiationPricing::CheckOutboundPayable(amount); !payable) {
    return payable.error();
  }
  return std::optional<InitiationOffer>(InitiationOffer{.amount_minor = amount, .floor_minor = billing.floor_minor});
}

void InitiationOffers::NoteOffered(const std::string& peer, const InitiationOffer& offer) {
  if (book_ && offer.amount_minor > 0) {
    (void)book_->MarkOffered(peer, offer.amount_minor, offer.floor_minor);
  }
}

int64_t InitiationOffers::OfferFrom(const std::string& peer) const {
  return book_ && !peer.empty() ? book_->Get(peer).offer_minor : 0;
}

bool InitiationOffers::Take(const std::string& peer, const int64_t amount_minor) {
  const int64_t floor = OurFloor();
  if (!book_ || floor <= 0) {
    return true;
  }
  if (!InitiationPricing::CheckOfferAgainstFloor(amount_minor, floor)) {
    return false;
  }
  (void)book_->MarkOffered(peer, amount_minor, floor);
  return true;
}

Roe<void> InitiationOffers::CheckDecision(const InitiationChargeDecision decision, const int64_t amount_minor) {
  if (decision == InitiationChargeDecision::TakeAll && amount_minor > 0 && !PaymentRailsAvailable()) {
    return Error("payment_unavailable: cannot collect charge yet");
  }
  return {};
}

void InitiationOffers::NoteOpen(const std::string& peer) {
  if (book_) {
    (void)book_->MarkOpen(peer);
  }
}

int64_t InitiationOffers::OurFloor() const {
  const auto floor = account_.InitiationFloor();
  return floor ? *floor : 0;
}

} // namespace pp::pricing
