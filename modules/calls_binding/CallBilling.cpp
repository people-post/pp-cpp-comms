#include "calls_binding/CallBilling.h"

#include "calls_binding/CallWords.h"
#include "pricing/InitiationPricing.h"

#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

namespace {

class CallBilling final : public calls::ICallBilling {
public:
  CallBilling(pricing::IInitiationBillingBook* book, const ILocalAccount& account) : offers_(book, account) {}

  bool Priced() const override { return offers_.Priced(); }

  Roe<std::optional<calls::CallOffer>> OfferTo(const std::string& invitee) const override {
    auto offer = offers_.OfferTo(invitee);
    if (!offer) {
      return offer.error();
    }
    if (!*offer) {
      return std::optional<calls::CallOffer>{};
    }
    return std::optional<calls::CallOffer>(
        {.amount_minor = (*offer)->amount_minor, .floor_minor = (*offer)->floor_minor, .currency = (*offer)->currency});
  }

  void NoteOffered(const std::string& invitee, const calls::CallOffer& offer) override {
    offers_.NoteOffered(
        invitee, {.amount_minor = offer.amount_minor, .floor_minor = offer.floor_minor, .currency = offer.currency});
  }

  int64_t OfferFrom(const std::string& inviter) const override { return offers_.OfferFrom(inviter); }

  bool TakeOffer(const std::string& inviter, const int64_t amount_minor) override {
    return offers_.Take(inviter, amount_minor);
  }

  Roe<void> CheckCharge(const calls::CallCharge charge, const int64_t amount_minor) const override {
    return pricing::InitiationOffers::CheckDecision(DecisionOf(charge), amount_minor);
  }

  void NoteOpen(const std::string& inviter) override { offers_.NoteOpen(inviter); }

  Roe<void> CheckRelayRate(const double rate) const override {
    return pricing::InitiationPricing::CheckRelayQuotePayable(rate);
  }

private:
  pricing::InitiationOffers offers_;
};

} // namespace

std::shared_ptr<calls::ICallBilling> MakeCallBilling(pricing::IInitiationBillingBook* book,
                                                     const ILocalAccount& account) {
  return std::make_shared<CallBilling>(book, account);
}

} // namespace pp::calls_binding
