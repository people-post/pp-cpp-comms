#pragma once

#include "calls/CallCharge.h"

#include "common/Error.h"

#include <cstdint>
#include <optional>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/** What an invite offers its invitee: `offer_amount_minor`, `floor_minor` and `currency` on the wire. */
struct CallOffer {
  int64_t amount_minor = 0;
  int64_t floor_minor = 0;
  std::string currency;
  bool operator==(const CallOffer&) const = default;
};

/**
 * What a call to or from someone costs, as calls ask it at each step of an invite and its answer: a port of calls' own.
 * The rules on money are whoever's answers it (`calls_binding` answers with pricing's). None bound: calls are free and
 * carry no price. Any thread.
 */
class ICallBilling {
public:
  virtual ~ICallBilling() = default;

  /** Whether anything has a price here: without it, an accept says nothing of an offer. */
  virtual bool Priced() const = 0;
  /** The offer due to `invitee`: none when nothing is due; an error when it is due and cannot be paid. */
  virtual Roe<std::optional<CallOffer>> OfferTo(const std::string& invitee) const = 0;
  /** An invite with `offer` went out to `invitee`. */
  virtual void NoteOffered(const std::string& invitee, const CallOffer& offer) = 0;
  /** What `inviter` offered us (0: nothing). */
  virtual int64_t OfferFrom(const std::string& inviter) const = 0;
  /** An invite of `inviter`'s with an offer of `amount_minor`: false when it is not enough. */
  virtual bool TakeOffer(const std::string& inviter, int64_t amount_minor) = 0;
  /** Whether answering an offer of `amount_minor` with `charge` can be carried out. */
  virtual Roe<void> CheckCharge(CallCharge charge, int64_t amount_minor) const = 0;
  /** We answered `inviter`: nothing is due between us any more. */
  virtual void NoteOpen(const std::string& inviter) = 0;
  /** A media relay's quote at `rate`: an error when a call cannot take it. */
  virtual Roe<void> CheckRelayRate(double rate) const = 0;
};

} // namespace pp::calls
