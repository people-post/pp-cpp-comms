// The price of a call on its invite and accept: what calls ask the billing, and what they write of its answers.
#include "calls/hub/CallInitiationBilling.h"

#include "calls/testing/FakeCallBilling.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

class CallInitiationBillingTest : public ::testing::Test {
protected:
  void SetUp() override { billing_.SetBilling(book_); }

  std::shared_ptr<testing::FakeCallBilling> book_ = std::make_shared<testing::FakeCallBilling>();
  CallInitiationBilling billing_;
};

TEST(CallNoBillingTest, CallsAreFreeAndCarryNoPrice) {
  CallInitiationBilling billing;
  EXPECT_TRUE(billing.CheckCanPlace({"peer"}, "me"));
  CallInviteDetail invite;
  EXPECT_TRUE(billing.FillInviteOffer("peer", invite));
  EXPECT_EQ(invite.offer_amount_minor, 0);
  billing.NoteInviteSent("peer", invite);
  EXPECT_TRUE(billing.TakeInboundOffer("peer", invite));
  EXPECT_TRUE(billing.CheckCanAccept(CallCharge::TakeAll, 5));
  CallAcceptDetail accept;
  billing.FillAccept(5, CallCharge::TakeAll, accept);
  EXPECT_EQ(accept.offer_amount_minor, 0);
  EXPECT_EQ(accept.charge_decision, CallCharge::Waive);
  billing.NoteAccepted("peer");
  EXPECT_EQ(billing.OfferFrom("peer"), 0);
}

TEST_F(CallInitiationBillingTest, PlacingAsksForEachOtherInvitee) {
  book_->cannot_pay = "paid";
  EXPECT_TRUE(billing_.CheckCanPlace({"free", "", "me"}, "me"));
  const auto refused = billing_.CheckCanPlace({"free", "paid"}, "me");
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().message, "cannot pay");
  EXPECT_TRUE(billing_.CheckCanPlace({"paid"}, "paid")) << "not ourselves";
}

TEST_F(CallInitiationBillingTest, TheInviteCarriesTheOfferDueAndItIsBookedOnceSent) {
  const CallOffer due{.amount_minor = 7, .floor_minor = 6, .currency = "pp_credit"};
  book_->offers["bob"] = due;
  CallInviteDetail invite;
  ASSERT_TRUE(billing_.FillInviteOffer("bob", invite));
  EXPECT_EQ(invite.offer_amount_minor, 7);
  EXPECT_EQ(invite.floor_minor, 6);
  EXPECT_EQ(invite.currency, "pp_credit");
  EXPECT_TRUE(book_->offered.empty()) << "not before it went";
  billing_.NoteInviteSent("bob", invite);
  EXPECT_EQ(book_->offered.at("bob"), due);

  CallInviteDetail nothing_due;
  ASSERT_TRUE(billing_.FillInviteOffer("ann", nothing_due));
  EXPECT_EQ(nothing_due.offer_amount_minor, 0);
  billing_.NoteInviteSent("ann", nothing_due);
  EXPECT_FALSE(book_->offered.contains("ann"));

  book_->cannot_pay = "eve";
  EXPECT_FALSE(billing_.FillInviteOffer("eve", nothing_due));
}

TEST_F(CallInitiationBillingTest, AnInboundOfferBelowTheFloorIsRefusedAndAnAcceptCarriesTheOther) {
  book_->floor = 10;
  CallInviteDetail invite{.call_id = "call:1", .offer_amount_minor = 5};
  EXPECT_FALSE(billing_.TakeInboundOffer("caller", invite));
  invite.offer_amount_minor = 10;
  EXPECT_TRUE(billing_.TakeInboundOffer("caller", invite));
  EXPECT_EQ(billing_.OfferFrom("caller"), 10);
  EXPECT_EQ(billing_.OfferFrom(""), 0);

  EXPECT_FALSE(billing_.CheckCanAccept(CallCharge::TakeAll, 10));
  EXPECT_TRUE(billing_.CheckCanAccept(CallCharge::Waive, 10));
  CallAcceptDetail accept;
  billing_.FillAccept(10, CallCharge::TakeAll, accept);
  EXPECT_EQ(accept.offer_amount_minor, 10);
  EXPECT_EQ(accept.charge_decision, CallCharge::TakeAll);
  billing_.NoteAccepted("caller");
  EXPECT_EQ(book_->opened, "caller");

  book_->priced = false;
  CallAcceptDetail plain;
  billing_.FillAccept(10, CallCharge::TakeAll, plain);
  EXPECT_EQ(plain.offer_amount_minor, 0) << "nothing has a price: the accept says nothing of one";
}

} // namespace
} // namespace pp::calls
