// Calls' billing over pricing's: every answer is pricing's, in calls' words.
#include "calls_binding/CallBilling.h"
#include "calls_binding/CallWords.h"

#include "common/Utilities.h"
#include "pricing/InitiationBillingStore.h"
#include "pricing/InitiationPricing.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

class FakeAccount final : public ILocalAccount {
public:
  Roe<std::string> GetAccountId() const override { return std::string("me"); }
  Roe<int64_t> InitiationFloor() const override { return floor; }
  int64_t floor = 0;
};

class CallBillingTest : public ::testing::Test {
protected:
  ~CallBillingTest() override {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  std::filesystem::path dir_ =
      std::filesystem::temp_directory_path() / ("pp_comms_call_billing_" + util::GenerateUuid());
  FakeAccount account_;
  pricing::InitiationBillingStore store_{dir_.string()};
  std::shared_ptr<calls::ICallBilling> billing_ = MakeCallBilling(&store_, account_);
};

TEST_F(CallBillingTest, AnOfferDueThatCannotBePaidIsPricingsError) {
  ASSERT_TRUE(store_.SetFloor("paid", 5));
  const auto due = billing_->OfferTo("paid");
  ASSERT_FALSE(due);
  EXPECT_EQ(due.error().message, pricing::InitiationPricing::CheckOutboundPayable(5).error().message);
  const auto free = billing_->OfferTo("free");
  ASSERT_TRUE(free && *free);
  EXPECT_EQ(**free, (calls::CallOffer{.amount_minor = 0, .floor_minor = 0, .currency = kPaymentCurrencyId}));
  billing_->NoteOpen("paid");
  const auto open = billing_->OfferTo("paid");
  ASSERT_TRUE(open);
  EXPECT_FALSE(*open) << "nothing is due to an open peer";
}

TEST_F(CallBillingTest, AnInboundOfferIsHeldToOurFloorAndBooked) {
  account_.floor = 10;
  EXPECT_FALSE(billing_->TakeOffer("caller", 9));
  EXPECT_EQ(billing_->OfferFrom("caller"), 0);
  EXPECT_TRUE(billing_->TakeOffer("caller", 10));
  EXPECT_EQ(billing_->OfferFrom("caller"), 10);
  EXPECT_EQ(store_.Get("caller").offer_minor, 10);
}

TEST_F(CallBillingTest, WhatWeOfferedIsBookedAsItWas) {
  billing_->NoteOffered("bob", {.amount_minor = 7, .floor_minor = 6, .currency = kPaymentCurrencyId});
  EXPECT_EQ(store_.Get("bob").offer_minor, 7);
  EXPECT_EQ(store_.Get("bob").floor_minor, 6);
}

TEST_F(CallBillingTest, TheDecisionAndTheRelaysRateArePricingsToo) {
  EXPECT_TRUE(billing_->Priced());
  EXPECT_FALSE(billing_->CheckCharge(calls::CallCharge::TakeAll, 5));
  EXPECT_TRUE(billing_->CheckCharge(calls::CallCharge::TakeAll, 0));
  EXPECT_TRUE(billing_->CheckCharge(calls::CallCharge::Waive, 5));
  EXPECT_TRUE(billing_->CheckRelayRate(0));
  const auto paid = billing_->CheckRelayRate(1.25);
  ASSERT_FALSE(paid);
  EXPECT_EQ(paid.error().message, pricing::InitiationPricing::CheckRelayQuotePayable(1.25).error().message);
}

TEST_F(CallBillingTest, WithNoBookNothingHasAPrice) {
  account_.floor = 10;
  const auto none = MakeCallBilling(nullptr, account_);
  EXPECT_FALSE(none->Priced());
  const auto offer = none->OfferTo("bob");
  ASSERT_TRUE(offer);
  EXPECT_FALSE(*offer);
  EXPECT_TRUE(none->TakeOffer("bob", 0)) << "our floor is not applied";
  none->NoteOffered("bob", {.amount_minor = 7});
  none->NoteOpen("bob");
  EXPECT_EQ(none->OfferFrom("bob"), 0);
}

TEST(CallWordsTest, EachWordHasItsOwnOnTheOtherSideWithTheSameName) {
  using calls::CallCharge;
  using calls::CallInvitePolicy;
  using pricing::InitiationChargeDecision;
  for (const CallCharge charge : {CallCharge::Waive, CallCharge::TakeAll}) {
    EXPECT_EQ(ChargeOf(DecisionOf(charge)), charge);
    EXPECT_STREQ(calls::CallChargeToWire(charge), pricing::InitiationChargeDecisionToWire(DecisionOf(charge)));
  }
  for (const char* word : {"take_all", "waive", "", "half"}) {
    EXPECT_EQ(DecisionOf(calls::CallChargeFromWire(word)), pricing::InitiationChargeDecisionFromWire(word)) << word;
  }
  for (const CallInvitePolicy policy :
       {CallInvitePolicy::Everyone, CallInvitePolicy::Contacts, CallInvitePolicy::Nobody}) {
    EXPECT_EQ(CallPolicyOf(LivePolicyOf(policy)), policy);
    EXPECT_STREQ(calls::CallInvitePolicyName(policy), conversation::LiveInvitePolicyName(LivePolicyOf(policy)));
  }
}

} // namespace
} // namespace pp::calls_binding
