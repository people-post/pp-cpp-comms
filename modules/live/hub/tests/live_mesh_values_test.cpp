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

LivePairIntent IntentFor(const bool offerer) {
  LivePairIntent intent;
  intent.peer_keys = {"12D3KooWPeer", "account:bob"};
  intent.offerer = offerer;
  intent.advertised_relays = {"12D3KooWRelayA", "12D3KooWRelayB"};
  intent.await_hold_ms = 9000;
  return intent;
}

LivePathPolicy RacingPolicy() {
  LivePathPolicy policy;
  policy.punch_at_start = false;
  policy.race_circuit_at_start = true;
  policy.standby_priority = LiveStandbyPriority::Low;
  return policy;
}

TEST(LiveMeshValues, AConnectReachesAsOffererAndAwaitsAsAnswerer) {
  const mesh::PeerReachRequest reach = MeshReachRequest(LivePairReachCase::Connect, IntentFor(true), RacingPolicy());
  EXPECT_EQ(reach.keys, (std::vector<std::string>{"12D3KooWPeer", "account:bob"}));
  EXPECT_EQ(reach.mode, mesh::PeerReachMode::Reach);
  EXPECT_FALSE(reach.exclude_direct);
  EXPECT_FALSE(reach.allow_punch);
  EXPECT_TRUE(reach.race_circuit);
  EXPECT_EQ(reach.advertised_relays.size(), 2u);
  EXPECT_EQ(reach.await_hold_ms, 0); // the offerer holds no wait

  const mesh::PeerReachRequest await = MeshReachRequest(LivePairReachCase::Connect, IntentFor(false), RacingPolicy());
  EXPECT_EQ(await.mode, mesh::PeerReachMode::Await);
  EXPECT_FALSE(await.race_circuit);             // no dial to race
  EXPECT_TRUE(await.advertised_relays.empty()); // a reach's only
  EXPECT_EQ(await.await_hold_ms, 9000);
}

TEST(LiveMeshValues, AConnectIsRelayedWhenThePolicyOrTheIntentSaysSo) {
  LivePathPolicy relay_only = RacingPolicy();
  relay_only.relay_only = true;
  EXPECT_TRUE(MeshReachRequest(LivePairReachCase::Connect, IntentFor(true), relay_only).exclude_direct);
  LivePairIntent insisting = IntentFor(true);
  insisting.insist_relayed = true;
  EXPECT_TRUE(MeshReachRequest(LivePairReachCase::Connect, insisting, RacingPolicy()).exclude_direct);
}

TEST(LiveMeshValues, AnAnswerersDialAndAReanchorReachWithTheConnectsPolicy) {
  for (const LivePairReachCase reach_case : {LivePairReachCase::AnswererDial, LivePairReachCase::Reanchor}) {
    LivePathPolicy policy = RacingPolicy();
    policy.relay_only = true;
    // The answerer reaches here too: the role does not decide.
    const mesh::PeerReachRequest reach = MeshReachRequest(reach_case, IntentFor(false), policy);
    EXPECT_EQ(reach.mode, mesh::PeerReachMode::Reach) << LivePairReachCaseName(reach_case);
    EXPECT_TRUE(reach.exclude_direct);
    EXPECT_FALSE(reach.allow_punch);
    EXPECT_TRUE(reach.race_circuit);
    EXPECT_EQ(reach.advertised_relays.size(), 2u);
    EXPECT_EQ(reach.await_hold_ms, 0);
  }
}

TEST(LiveMeshValues, AStandbyIsACircuitAtThePolicysPriority) {
  const mesh::PeerReachRequest dialled = MeshReachRequest(LivePairReachCase::Standby, IntentFor(false), RacingPolicy());
  EXPECT_EQ(dialled.mode, mesh::PeerReachMode::Reach);
  EXPECT_TRUE(dialled.exclude_direct);
  EXPECT_EQ(dialled.circuit_standby_priority, mesh::CircuitStandbyPriority::Low);
  EXPECT_FALSE(dialled.race_circuit);
  EXPECT_TRUE(dialled.advertised_relays.empty());
  LivePairIntent punched = IntentFor(false);
  punched.on_punched_link = true;
  EXPECT_EQ(MeshReachRequest(LivePairReachCase::Standby, punched, RacingPolicy()).circuit_standby_priority,
            mesh::CircuitStandbyPriority::Medium);
}

TEST(LiveMeshValues, ATxOnlyEscalationIsACircuitByRole) {
  const mesh::PeerReachRequest offerer =
      MeshReachRequest(LivePairReachCase::TxOnlyEscalate, IntentFor(true), RacingPolicy());
  EXPECT_EQ(offerer.mode, mesh::PeerReachMode::Reach);
  EXPECT_TRUE(offerer.exclude_direct);
  EXPECT_FALSE(offerer.race_circuit);
  EXPECT_TRUE(offerer.advertised_relays.empty());
  EXPECT_EQ(MeshReachRequest(LivePairReachCase::TxOnlyEscalate, IntentFor(false), RacingPolicy()).mode,
            mesh::PeerReachMode::Await);
}

TEST(LiveMeshValues, ALinkKindKeepsAPunchedDirectLink) {
  EXPECT_EQ(LivePairLinkOf(mesh::PeerLinkKind::Direct).kind, LiveLinkKind::Direct);
  EXPECT_FALSE(LivePairLinkOf(mesh::PeerLinkKind::Direct).punched);
  EXPECT_EQ(LivePairLinkOf(mesh::PeerLinkKind::Punched).kind, LiveLinkKind::Direct);
  EXPECT_TRUE(LivePairLinkOf(mesh::PeerLinkKind::Punched).punched);
  EXPECT_EQ(LivePairLinkOf(mesh::PeerLinkKind::Relayed).kind, LiveLinkKind::Relayed);
  EXPECT_EQ(LivePairLinkOf(mesh::PeerLinkKind::Unknown).kind, LiveLinkKind::Unknown);
}

TEST(LiveMeshValuesTest, ARelaysHealthIsItsSessionAndTheLinkToIt) {
  mesh::MediaRelayClientHealth relay;
  relay.attached = true;
  relay.link_available = true;
  relay.link_id = 7;
  relay.reliable_sent = 100;
  relay.retransmits = 3;
  relay.srtt_ms = 42;
  const LiveRelayHealth health = LiveRelayHealthOf(relay);
  EXPECT_TRUE(health.attached);
  EXPECT_TRUE(health.link.available);
  EXPECT_EQ(health.link.link_id, 7u);
  EXPECT_EQ(health.link.reliable_sent, 100u);
  EXPECT_EQ(health.link.retransmits, 3u);
  EXPECT_EQ(health.link.srtt_ms, 42);
  EXPECT_FALSE(LiveRelayHealthOf({}).link.available) << "attached to this device's own hop: no link";
}

} // namespace
} // namespace pp::live
