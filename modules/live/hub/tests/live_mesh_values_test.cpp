#include "live/hub/LiveMeshValues.h"

#include <gtest/gtest.h>

namespace pp::live {
namespace {

mesh::MediaRelayQuote FullQuote() {
  mesh::MediaRelayQuote quote;
  quote.ok = true;
  quote.error = "none";
  quote.quote_id = "q-1";
  quote.a_up_bps = 1;
  quote.a_down_bps = 2;
  quote.b_up_bps = 3;
  quote.b_down_bps = 4;
  quote.pricing_mode = "metered";
  quote.rate = 0.5;
  quote.ceiling_bytes = 5;
  quote.ceiling_amount = 6.5;
  quote.video_levels = {1, 3};
  quote.data = true;
  quote.publishers = true;
  return quote;
}

TEST(LiveMeshValues, AQuoteReadsEveryFieldTheRelaySent) {
  const LiveRelayQuote quote = LiveRelayQuoteOf(FullQuote());
  EXPECT_TRUE(quote.ok);
  EXPECT_EQ(quote.error, "none");
  EXPECT_EQ(quote.quote_id, "q-1");
  EXPECT_EQ(quote.a_up_bps, 1);
  EXPECT_EQ(quote.a_down_bps, 2);
  EXPECT_EQ(quote.b_up_bps, 3);
  EXPECT_EQ(quote.b_down_bps, 4);
  EXPECT_EQ(quote.pricing_mode, "metered");
  EXPECT_DOUBLE_EQ(quote.rate, 0.5);
  EXPECT_EQ(quote.ceiling_bytes, 5);
  EXPECT_DOUBLE_EQ(quote.ceiling_amount, 6.5);
  EXPECT_EQ(quote.video_levels, (std::vector<uint8_t>{1, 3}));
  EXPECT_TRUE(quote.data);
  EXPECT_TRUE(quote.publishers);
}

TEST(LiveMeshValues, TheProductsGateDecidesOnTheMeshsQuote) {
  EXPECT_FALSE(MeshQuoteGate({})) << "no gate: the mesh accepts every quote, as before";
  double seen = -1;
  const auto gate = MeshQuoteGate([&seen](const LiveRelayQuote& quote) -> Roe<void> {
    seen = quote.rate;
    return Error("declined");
  });
  ASSERT_TRUE(gate);
  EXPECT_FALSE(gate(FullQuote()));
  EXPECT_DOUBLE_EQ(seen, 0.5);
}

} // namespace
} // namespace pp::live
