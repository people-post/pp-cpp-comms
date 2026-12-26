#include "calls/hub/CallInitiationBilling.h"

#include "common/LogText.h"

#include "calls/types/Names.h"

namespace pp::calls {

CallInitiationBilling::CallInitiationBilling() {
  redirectLogger("CallInitiationBilling");
}

Roe<void> CallInitiationBilling::CheckCanPlace(const std::vector<std::string>& invitees,
                                               const std::string& local_identity) const {
  if (!billing_) {
    return {};
  }
  for (const std::string& invitee : invitees) {
    if (invitee.empty() || invitee == local_identity) {
      continue;
    }
    if (auto offer = billing_->OfferTo(invitee); !offer) {
      return offer.error();
    }
  }
  return {};
}

Roe<void> CallInitiationBilling::FillInviteOffer(const std::string& invitee, CallInviteDetail& invite) const {
  if (!billing_) {
    return {};
  }
  const auto offer = billing_->OfferTo(invitee);
  if (!offer) {
    return offer.error();
  }
  if (*offer) {
    invite.offer_amount_minor = (*offer)->amount_minor;
    invite.floor_minor = (*offer)->floor_minor;
    invite.currency = (*offer)->currency;
  }
  return {};
}

void CallInitiationBilling::NoteInviteSent(const std::string& invitee, const CallInviteDetail& invite) {
  if (billing_ && invite.offer_amount_minor > 0) {
    billing_->NoteOffered(
        invitee,
        {.amount_minor = invite.offer_amount_minor, .floor_minor = invite.floor_minor, .currency = invite.currency});
  }
}

int64_t CallInitiationBilling::OfferFrom(const std::string& peer_identity) const {
  return billing_ && !peer_identity.empty() ? billing_->OfferFrom(peer_identity) : 0;
}

Roe<void> CallInitiationBilling::CheckCanAccept(const CallCharge charge, const int64_t offer_minor) const {
  return billing_ ? billing_->CheckCharge(charge, offer_minor) : Roe<void>();
}

void CallInitiationBilling::FillAccept(const int64_t offer_minor, const CallCharge charge,
                                       CallAcceptDetail& accept) const {
  // The recipient chooses waive (0) or take_all (checked before).
  if (billing_ && billing_->Priced()) {
    accept.offer_amount_minor = offer_minor;
    accept.charge_decision = charge;
  }
}

void CallInitiationBilling::NoteAccepted(const std::string& inviter) {
  if (billing_) {
    billing_->NoteOpen(inviter);
  }
}

bool CallInitiationBilling::TakeInboundOffer(const std::string& sender_identity, const CallInviteDetail& invite) {
  if (!billing_ || billing_->TakeOffer(sender_identity, invite.offer_amount_minor)) {
    return true;
  }
  log().info << "CallInvite rejected offer_too_low call_id=" << pp::logging::LogId(invite.call_id)
             << " offer=" << invite.offer_amount_minor;
  return false;
}

} // namespace pp::calls
