// Pricing's kinds are declared (delivery's MessageKinds): released stream lines a stranger's first step may carry.
#include "pricing/InitiationBillingCodec.h"
#include "pricing/PaymentPromiseWireCodec.h"
#include "pricing/PricingControlFamilies.h"

#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>
#include "pricing/types/Names.h"

namespace pp::pricing {
namespace {

void ExpectDeclared(const std::string& wire, const std::string& owner) {
  SCOPED_TRACE(wire);
  const MessageKind* kind = FindMessageKind(wire);
  ASSERT_NE(kind, nullptr) << "not declared";
  EXPECT_EQ(kind->owner, owner);
  EXPECT_EQ(kind->category, MessageCategory::Fact);
  EXPECT_EQ(CarrierOf(*kind), MessageCarrier::Stream);
}

TEST(PricingKindsTest, EveryBillingAndPromiseTypeIsDeclared) {
  for (const auto type : {InitiationBillingControlType::ChargeRequired, InitiationBillingControlType::InitiationOffer,
                          InitiationBillingControlType::InitiationAccept}) {
    ExpectDeclared(InitiationBillingCodec::ControlTypeToWire(type), kInitiationBillingFamily);
  }
  for (const auto type : {PaymentPromiseControlType::PromiseOffer, PaymentPromiseControlType::PromiseAccept,
                          PaymentPromiseControlType::PromiseOutcome}) {
    ExpectDeclared(PaymentPromiseWireCodec::ControlTypeToWire(type), kPaymentPromiseFamily);
  }
}

} // namespace
} // namespace pp::pricing
