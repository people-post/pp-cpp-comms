#include "pricing/types/PricingTypes.h"

#include <gtest/gtest.h>
#include "pricing/types/Names.h"

namespace {

TEST(PricingTypesTest, CurrencyStub) {
  EXPECT_STREQ(pp::pricing::kPaymentCurrencyId, "pp_credit");
  EXPECT_STREQ(pp::pricing::kPricingCurrencyDisplayName, "Credits");
  EXPECT_FALSE(pp::pricing::PaymentRailsAvailable());
}

} // namespace
