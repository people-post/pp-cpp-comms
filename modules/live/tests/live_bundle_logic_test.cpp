#include "live/LiveBundleLogic.h"
#include "live/LivePairSessionLogic.h"

#include <gtest/gtest.h>

#include <utility>
#include "live/types/Names.h"

namespace pp::live {
namespace {

TEST(LiveBundleLogicTest, InboundHelloYieldsWhenOutboundLosesGlare) {
  LiveInboundHelloContext ctx;
  ctx.phase = LiveBundlePhase::OutboundHello;
  ctx.has_outbound_control = true;
  ctx.offerer = true;
  ctx.local_wins_glare = false;
  EXPECT_EQ(DecideLiveInboundHello(ctx), LiveInboundHelloDecision::AcceptAndYield);
}

TEST(LiveBundleLogicTest, InboundHelloYieldsWhenLoserOutboundNotBoundYet) {
  LiveInboundHelloContext ctx;
  ctx.phase = LiveBundlePhase::OutboundHello;
  ctx.has_outbound_control = false;
  ctx.offerer = true;
  ctx.local_wins_glare = false;
  EXPECT_EQ(DecideLiveInboundHello(ctx), LiveInboundHelloDecision::AcceptAndYield);
}

TEST(LiveBundleLogicTest, InboundHelloRejectsGlareWhenOutboundWins) {
  LiveInboundHelloContext ctx;
  ctx.phase = LiveBundlePhase::OutboundHello;
  ctx.has_outbound_control = true;
  ctx.offerer = true;
  ctx.local_wins_glare = true;
  EXPECT_EQ(DecideLiveInboundHello(ctx), LiveInboundHelloDecision::RejectGlare);
}

// Simultaneous open over one link: both sides are in OutboundHello and receive the other's
// hello. Exactly one must RejectGlare and the other AcceptAndYield — for every role pairing and
// PeerId order. Dogfood / hard-lab COLD-DIRTY: offerer with the lower PeerId + answerer both
// yielded, both bundles closed "peer_close", both sides ConnectFailed.
TEST(LiveBundleLogicTest, SimultaneousOpenHasExactlyOneWinner) {
  const std::pair<const char*, const char*> ids[] = {{"QmA", "QmB"}, {"QmB", "QmA"}};
  for (const auto& [a_id, b_id] : ids) {
    for (const bool a_offerer : {true, false}) {
      for (const bool b_offerer : {true, false}) {
        auto decide = [](bool local_offerer, bool remote_offerer, const char* local, const char* remote) {
          LiveInboundHelloContext ctx;
          ctx.phase = LiveBundlePhase::OutboundHello;
          ctx.has_outbound_control = true;
          ctx.offerer = local_offerer;
          ctx.local_wins_glare = LocalWinsPairGlareForRoles(local_offerer, remote_offerer, local, remote);
          return DecideLiveInboundHello(ctx);
        };
        const auto a = decide(a_offerer, b_offerer, a_id, b_id);
        const auto b = decide(b_offerer, a_offerer, b_id, a_id);
        const int rejects = (a == LiveInboundHelloDecision::RejectGlare) + (b == LiveInboundHelloDecision::RejectGlare);
        const int yields =
            (a == LiveInboundHelloDecision::AcceptAndYield) + (b == LiveInboundHelloDecision::AcceptAndYield);
        EXPECT_EQ(rejects, 1) << "a=" << a_id << (a_offerer ? "/offerer" : "/answerer") << " b=" << b_id
                              << (b_offerer ? "/offerer" : "/answerer");
        EXPECT_EQ(yields, 1);
      }
    }
  }
}

TEST(LiveBundleLogicTest, OffererBeatsAnswererRegardlessOfPeerId) {
  EXPECT_TRUE(LocalWinsPairGlareForRoles(true, false, "QmA", "QmB"));
  EXPECT_FALSE(LocalWinsPairGlareForRoles(false, true, "QmB", "QmA"));
  // Same role (e.g. both retried as offerer): PeerId order.
  EXPECT_TRUE(LocalWinsPairGlareForRoles(true, true, "QmB", "QmA"));
  EXPECT_FALSE(LocalWinsPairGlareForRoles(true, true, "QmA", "QmB"));
}

TEST(LiveBundleLogicTest, InboundHelloBusyWhenMediaReadyOrOtherBundle) {
  LiveInboundHelloContext ctx;
  ctx.phase = LiveBundlePhase::MediaReady;
  EXPECT_EQ(DecideLiveInboundHello(ctx), LiveInboundHelloDecision::RejectBusy);

  ctx.phase = LiveBundlePhase::Idle;
  ctx.other_bundle_busy = true;
  EXPECT_EQ(DecideLiveInboundHello(ctx), LiveInboundHelloDecision::RejectBusy);
}

TEST(LiveBundleLogicTest, HelloAckIgnoresStaleAfterYield) {
  LiveHelloAckContext ctx;
  ctx.phase = LiveBundlePhase::InboundHello;
  ctx.ack_ok = false;
  ctx.from_outbound_control = true;
  ctx.offerer = true;
  ctx.local_wins_glare = false;
  EXPECT_EQ(DecideLiveHelloAck(ctx), LiveHelloAckDecision::IgnoreStale);
}

TEST(LiveBundleLogicTest, HelloAckProceedsOnOutboundOk) {
  LiveHelloAckContext ctx;
  ctx.phase = LiveBundlePhase::OutboundHello;
  ctx.ack_ok = true;
  ctx.from_outbound_control = true;
  EXPECT_EQ(DecideLiveHelloAck(ctx), LiveHelloAckDecision::ProceedToMedia);
}

TEST(LiveBundleLogicTest, HelloAckYieldsOutboundOnOffererNack) {
  LiveHelloAckContext ctx;
  ctx.phase = LiveBundlePhase::OutboundHello;
  ctx.ack_ok = false;
  ctx.from_outbound_control = true;
  ctx.offerer = true;
  ctx.local_wins_glare = true; // even if local thought it won, yield for dual-dial recovery
  EXPECT_EQ(DecideLiveHelloAck(ctx), LiveHelloAckDecision::YieldOutbound);
}

// A refusal for glare means the peer's own hello is on its way: the answerer waits for it too, instead of failing the
// leg — the refusal can come first (another link's, or with Amp v9 another channel's, order is not kept).
TEST(LiveBundleLogicTest, AnAnswerersHelloRefusedForGlareYieldsToThePeersHello) {
  LiveHelloAckContext ctx;
  ctx.phase = LiveBundlePhase::OutboundHello;
  ctx.ack_ok = false;
  ctx.from_outbound_control = true;
  ctx.offerer = false;
  ctx.refused_for_glare = true;
  EXPECT_EQ(DecideLiveHelloAck(ctx), LiveHelloAckDecision::YieldOutbound);
  ctx.refused_for_glare = false; // busy, or a refusal of another kind: the leg fails, as before
  EXPECT_EQ(DecideLiveHelloAck(ctx), LiveHelloAckDecision::Fail);
}

TEST(LiveBundleLogicTest, PhaseMapsMatchSessionVocabulary) {
  EXPECT_EQ(LiveBundlePhaseToSessionPhase(LiveBundlePhase::OutboundHello), LivePairSessionPhase::HelloOutbound);
  EXPECT_EQ(LiveBundlePhaseToSessionPhase(LiveBundlePhase::MediaReady), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(LiveBundlePhaseToLinkPhase(LiveBundlePhase::AwaitingMedia), LiveLinkPhase::AwaitingMedia);
  EXPECT_TRUE(LocalWinsPairGlare("b", "a"));
}

} // namespace
} // namespace pp::live

// A hello from a PeerId other than the one the call's bundle is bound to is refused in every
// phase — above all when we dial and lose glare, where a stranger's hello would pass for the answer.
TEST(LiveBundleLogicTest, AHelloFromAnotherPeerIsRefusedInEveryPhase) {
  using namespace pp::live;
  for (const LiveBundlePhase phase :
       {LiveBundlePhase::Idle, LiveBundlePhase::OutboundHello, LiveBundlePhase::InboundHello,
        LiveBundlePhase::AwaitingMedia, LiveBundlePhase::MediaReady}) {
    for (const bool local_wins : {true, false}) {
      LiveInboundHelloContext ctx;
      ctx.phase = phase;
      ctx.has_outbound_control = phase == LiveBundlePhase::OutboundHello;
      ctx.local_wins_glare = local_wins;
      ctx.from_another_peer = true;
      EXPECT_EQ(DecideLiveInboundHello(ctx), LiveInboundHelloDecision::RejectPeer)
          << static_cast<int>(phase) << " wins=" << local_wins;
    }
  }
  LiveInboundHelloContext same_peer;
  same_peer.phase = LiveBundlePhase::OutboundHello;
  same_peer.has_outbound_control = true;
  same_peer.local_wins_glare = false;
  EXPECT_EQ(DecideLiveInboundHello(same_peer), LiveInboundHelloDecision::AcceptAndYield)
      << "the peer itself still wins glare as before";
}
