#pragma once

#include "core/people/types/ILocalAccount.h"
#include "core/payment/PaymentTypes.h"
#include "pricing/IInitiationBillingBook.h"
#include "pricing/types/PricingTypes.h"

#include "common/Error.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "pricing/types/Names.h"

namespace pp::pricing {

/** What a first contact offers its peer: at least the peer's floor, 0 when it is free. */
struct InitiationOffer {
  int64_t amount_minor = 0;
  int64_t floor_minor = 0;
  std::string currency = kPaymentCurrencyId;
  bool operator==(const InitiationOffer&) const = default;
};

/**
 * What a first contact with `peer` has to offer, by the book alone: none when the pair is open or nothing has a price (no
 * book); an error when it cannot be paid. It books nothing.
 */
Roe<std::optional<InitiationOffer>> InitiationOfferDue(const IInitiationBillingBook* book, const std::string& peer);

/**
 * The offers of first contacts, over the per-peer book: what we offer a peer that is not open yet and whether we can pay
 * it, what a peer offered us against our floor, and the pair opened. Whatever carries the offer (a call's invite today)
 * asks here at each step. With no book, contact is free and carries no price. As thread-safe as the book and the account.
 */
class InitiationOffers {
public:
  /** `book` may be null; both outlive this. */
  InitiationOffers(IInitiationBillingBook* book, const ILocalAccount& account) : book_(book), account_(account) {}

  /** Whether anything has a price here: a book is bound. */
  bool Priced() const { return book_ != nullptr; }

  /** InitiationOfferDue, over this book. */
  Roe<std::optional<InitiationOffer>> OfferTo(const std::string& peer) const;
  /** `offer` went out to `peer`; one of 0 is not booked. */
  void NoteOffered(const std::string& peer, const InitiationOffer& offer);

  /** What `peer` offered us (0: nothing). */
  int64_t OfferFrom(const std::string& peer) const;
  /** An offer of `amount_minor` from `peer`: false when it is below our floor; else it is booked. */
  bool Take(const std::string& peer, int64_t amount_minor);
  /** Whether `decision` on an offer of `amount_minor` can be carried out: taking it needs rails to collect it on. */
  static Roe<void> CheckDecision(InitiationChargeDecision decision, int64_t amount_minor);
  /** We let `peer` in: the pair is open, and nothing is due any more. */
  void NoteOpen(const std::string& peer);

private:
  /** 0: we charge nothing, or it could not be read. */
  int64_t OurFloor() const;

  IInitiationBillingBook* book_;
  const ILocalAccount& account_;
};

} // namespace pp::pricing
