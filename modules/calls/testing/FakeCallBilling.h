#pragma once

#include "calls/ICallBilling.h"

#include <cstdint>
#include <map>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls::testing {

/** A billing a test sets up: what each invitee is due, our floor, the dearest relay; and what calls told it. */
class FakeCallBilling final : public ICallBilling {
public:
  bool Priced() const override { return priced; }
  Roe<std::optional<CallOffer>> OfferTo(const std::string& invitee) const override {
    if (cannot_pay == invitee && !invitee.empty()) {
      return Error("cannot pay");
    }
    const auto due = offers.find(invitee);
    return due == offers.end() ? std::optional<CallOffer>() : std::optional<CallOffer>(due->second);
  }
  void NoteOffered(const std::string& invitee, const CallOffer& offer) override { offered[invitee] = offer; }
  int64_t OfferFrom(const std::string& inviter) const override {
    const auto booked = taken.find(inviter);
    return booked == taken.end() ? 0 : booked->second;
  }
  bool TakeOffer(const std::string& inviter, const int64_t amount_minor) override {
    if (amount_minor < floor) {
      return false;
    }
    taken[inviter] = amount_minor;
    return true;
  }
  Roe<void> CheckCharge(const CallCharge charge, const int64_t amount_minor) const override {
    return charge == CallCharge::TakeAll && amount_minor > 0 ? Roe<void>(Error("cannot collect")) : Roe<void>();
  }
  void NoteOpen(const std::string& inviter) override { opened = inviter; }
  Roe<void> CheckRelayRate(const double rate) const override {
    return rate <= most_rate ? Roe<void>() : Roe<void>(Error("too dear"));
  }

  bool priced = true;
  std::map<std::string, CallOffer> offers;
  std::string cannot_pay;
  int64_t floor = 0;
  double most_rate = 0;

  std::map<std::string, CallOffer> offered;
  std::map<std::string, int64_t> taken;
  std::string opened;
};

} // namespace pp::calls::testing
