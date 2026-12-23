#include "live/hub/LiveMeshValues.h"
#include "live/hub/LiveSenderInstance.h"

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

TEST(LiveMeshValues, APunchSignalCrossesBothWaysUnchanged) {
  mesh::PunchSignal mesh_signal;
  mesh_signal.epoch_id = "e-7";
  mesh_signal.window_ms = 900;
  mesh_signal.addrs = {"/ip4/192.0.2.1/udp/4001", "/ip4/198.51.100.2/udp/4002"};
  mesh_signal.peer_id = "12D3KooWpeer";
  const LivePunchSignal live = LivePunchSignalOf(mesh_signal);
  EXPECT_EQ(live.epoch_id, "e-7");
  EXPECT_EQ(live.window_ms, 900);
  EXPECT_EQ(live.addrs, mesh_signal.addrs);
  EXPECT_EQ(live.peer_id, "12D3KooWpeer");
  const mesh::PunchSignal back = MeshPunchSignal(live);
  EXPECT_EQ(back.epoch_id, mesh_signal.epoch_id);
  EXPECT_EQ(back.window_ms, mesh_signal.window_ms);
  EXPECT_EQ(back.addrs, mesh_signal.addrs);
  EXPECT_EQ(back.peer_id, mesh_signal.peer_id);
}

TEST(LiveMeshValues, ANetworkChangeTakesTheMeshsDecisionOrNone) {
  MobilityAttachment attachment;
  attachment.online = true;
  attachment.cellular = true;
  // No mesh change to give (the mesh not running): the attachment only, as the calls' reaction did with a null.
  const LiveNetworkChange alone = LiveNetworkChangeOf(attachment, nullptr);
  EXPECT_TRUE(alone.attachment.cellular);
  EXPECT_FALSE(alone.changed);
  EXPECT_FALSE(alone.moved);
  // With one, `moved` is the mesh's own decision to probe its links again.
  mesh::LocalNetworkChange mesh_change;
  mesh_change.was_online = true;
  mesh_change.online = true;
  mesh_change.attachment_changed = true;
  const LiveNetworkChange with = LiveNetworkChangeOf(attachment, &mesh_change);
  EXPECT_TRUE(with.changed);
  EXPECT_EQ(with.moved, mesh::DecideLocalNetworkReaction(mesh_change).probe_links);
}

TEST(LiveMeshValues, ASenderInstanceIsNeverZeroAndNotRepeated) {
  const uint64_t first = NewLiveSenderInstance();
  const uint64_t second = NewLiveSenderInstance();
  EXPECT_NE(first, 0u);
  EXPECT_NE(second, 0u);
  EXPECT_NE(first, second);
}

} // namespace
} // namespace pp::live
