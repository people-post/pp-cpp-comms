#pragma once

#include "calls/CallTypes.h"
#include "calls/ICallBilling.h"
#include "common/Error.h"
#include "common/Module.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * The price of a call on its invite and accept: asks the billing (ICallBilling) at each step and writes its answers into
 * the message, or reads them from it. No billing bound: calls are free and carry no price. The call session workflow asks
 * at each step. Calls owner.
 */
class CallInitiationBilling : public Module {
public:
  CallInitiationBilling();

  void SetBilling(std::shared_ptr<ICallBilling> billing) { billing_ = std::move(billing); }

  /** Placing a call to `invitees`: refused when an offer is due and it cannot be paid. */
  Roe<void> CheckCanPlace(const std::vector<std::string>& invitees, const std::string& local_identity) const;
  /** The offer `invitee` gets (none once open), onto `invite`; refused when it cannot be paid. */
  Roe<void> FillInviteOffer(const std::string& invitee, CallInviteDetail& invite) const;
  /** The invite went out: book its offer. */
  void NoteInviteSent(const std::string& invitee, const CallInviteDetail& invite);

  /** The offer `peer_identity` made us (0: none). */
  int64_t OfferFrom(const std::string& peer_identity) const;
  /** Accepting with `charge` on `offer_minor`: refused when it cannot be collected. */
  Roe<void> CheckCanAccept(CallCharge charge, int64_t offer_minor) const;
  /** Our accept carries the offer and our decision (where calls have a price). */
  void FillAccept(int64_t offer_minor, CallCharge charge, CallAcceptDetail& accept) const;
  /** Our accept went out: `inviter` is open. */
  void NoteAccepted(const std::string& inviter);

  /** An inbound invite: false when its offer is below our floor (decline it); else its offer is booked. */
  bool TakeInboundOffer(const std::string& sender_identity, const CallInviteDetail& invite);

private:
  std::shared_ptr<ICallBilling> billing_;
};

} // namespace pp::calls
