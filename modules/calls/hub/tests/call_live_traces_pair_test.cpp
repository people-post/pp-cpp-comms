// live-sessions S2: golden traces of today's 1:1 path (CallDirectPath) on the deterministic simulator — what the path
// reports up and the frames each end got, per scenario (PHASES S2), in live_traces/pair_*.trace. Each later step keeps
// them equal or changes them in a named commit with the reason (LS004); PP_UPDATE_LIVE_TRACES=1 rewrites them.
//
// A is the device under test (the offerer, CallDirectPath over the simulated pair transport, dial registry and circuit
// reach); B is a scripted answerer. Both send a frame every 40 ms once connected; a trace counts what reached each end
// per window (`frames B:25`), not each frame. Pinned as today's paths do it, oddities included: the first connect
// reports `connected` twice, the relayed standby is tried 5 s after a connect.
#include "calls/hub/tests/call_live_sim_fixtures.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using live_sim::FrameTally;
using live_sim::MatchesGoldenTrace;
using live_testing::SimLinkSpec;
using live_testing::SimNat;
using live_testing::SimPathKind;

class PairTraceTest : public live_sim::PairOnTheSimulatorTest {
protected:
  /**
   * The frames each end got since the last tally, and A's people as its screen reads them (S5c's pin: the call's live
   * session's view; a 1:1 call has no group path, so nobody reads as quiet), into the trace.
   */
  void Tally() {
    tally_.Note({"A", "B"});
    live_sim::NotePeople(sim_, "A", sessions_, kCall, "account:local", live_session_.View());
  }
  std::string Golden() { return sim_.Trace().GoldenText(live_sim::PerFrameLines()); }
  bool LiveOn(LiveLinkKind kind) const { return DirectLive() && a_.ActiveLinkKind() == kind; }

  /** A places the call; once it is live both ends talk. */
  void ConnectAndTalk(int64_t budget_ms = 5'000) {
    PlaceAndStart();
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return DirectLive(); }, budget_ms)) << sim_.Trace().Text();
    a_send_.Start();
    b_send_.Start();
  }

  /** The end of a scenario: what each end got last, the senders stopped, the trace against its golden file. */
  void Finish(const std::string& name) {
    Tally();
    a_send_.Stop();
    b_send_.Stop();
    EXPECT_TRUE(MatchesGoldenTrace(name, Golden()));
  }

  /** A, the answerer, before the call's key: its row's epoch 2 has no key stored yet (V015: the offerer sends it). */
  void AnswerBeforeTheKey() {
    auto session = sessions_.LoadSession(kCall);
    ASSERT_TRUE(session && session->has_value());
    CallSession updated = **session;
    updated.media_epoch = 2;
    updated.media_key_id = "mk:2";
    ASSERT_TRUE(sessions_.UpsertSession(updated));
    host_.live.AdmitInvited(kCall, {"account:peer"});
    host_.live.MarkAccepting(kCall);
    host_.live.MarkJoined(kCall);
    host_.live.SetMediaStatus(kCall, CallMediaStatus::DirectConnecting, "test");
    // As calls' session manager: the key is ready, the answerer starts.
    on_report_ = [this](const DirectReport& report) {
      if (const auto* ready = std::get_if<direct_report::MediaKeyReady>(&report)) {
        OnCallsOwner([&] { bridge_->ScheduleStartMediaAsAnswerer(ready->call_id, ready->peer_identity); });
      }
    };
    OnCallsOwner([&] { bridge_->ScheduleStartMediaAsAnswerer(kCall, "account:peer"); });
    sim_.Note("A", "answers (no key yet)");
  }

  /** The pair's path policy from the two mobility classes (K013): ours Stationary, the peer's `peer_class_`. */
  void UseMobilityPolicy() {
    mobility_policy_.SetPathPolicySource(
        [this](const LiveSessionId&) { return DecideCallPathPolicy(MobilityClass::Stationary, peer_class_); });
    OnCallsOwner([&] { bridge_->SetLivePolicy(&mobility_policy_); });
  }

  FrameTally tally_{sim_};
  MobilityClass peer_class_ = MobilityClass::Stationary;
  CallLivePolicy mobility_policy_;
};

// --- Connect -----------------------------------------------------------------------------------------------------

TEST_F(PairTraceTest, ConnectDirect) {
  ConnectAndTalk();
  EXPECT_EQ(a_.ActiveLinkKind(), LiveLinkKind::Direct);
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(9'000); // the relayed standby's first try (5 s after the connect): no circuit to the peer
  Finish("pair_connect_direct");
}

TEST_F(PairTraceTest, ConnectPunched) {
  net_.SetNat("A", "B", SimNat::PunchNeeded); // a dial never lands; a punch does
  ConnectAndTalk(20'000);
  EXPECT_EQ(a_.ActiveLinkKind(), LiveLinkKind::Direct);
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(9'000);
  Finish("pair_connect_punched");
}

TEST_F(PairTraceTest, ConnectCircuit) {
  net_.SetNat("A", "B", SimNat::CircuitOnly); // neither lands: only the relayed path carries the pair
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  ConnectAndTalk(20'000);
  EXPECT_EQ(a_.ActiveLinkKind(), LiveLinkKind::Relayed);
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(9'000); // on the relay: the direct upgrade's punches (3 s after) find the NAT closed
  Finish("pair_connect_circuit");
}

// --- A path that goes ---------------------------------------------------------------------------------------------

TEST_F(PairTraceTest, LinkDropAndQuietRebind) {
  // K011: the call's path goes with no standby, but the peer is still Connected on a relayed link (another use of it):
  // the offerer moves the call there at once and nobody hears Reconnecting. On the relay, its upgrade punch (3 s later)
  // takes the call back onto the direct path once that is up again.
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  ConnectAndTalk();
  sim_.Advance(1'000);
  net_.SetAssociated("A", "B", SimPathKind::Relayed, true);
  Tally();
  net_.SetLinkUp("A", "B", false);
  sim_.Advance(2'000);
  EXPECT_EQ(a_.ActiveLinkKind(), LiveLinkKind::Relayed);
  Tally();
  net_.SetLinkUp("A", "B", true);
  sim_.Advance(10'000);
  Finish("pair_link_drop_quiet_rebind");
}

TEST_F(PairTraceTest, LinkDropReconnects) {
  // No other link: Reconnecting, the offerer re-anchors every 2 s, the link comes back inside the window (K014).
  ConnectAndTalk();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("A", "B", false);
  sim_.Advance(6'000);
  Tally();
  net_.SetLinkUp("A", "B", true);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return LiveOn(LiveLinkKind::Direct); }, 10'000)) << sim_.Trace().Text();
  sim_.Advance(2'000);
  Finish("pair_link_drop_reconnects");
}

TEST_F(PairTraceTest, LinkGoneDropsTheCall) {
  // No link back within the reconnect window: the call drops (K014: a connected call drops, it never times out).
  ConnectAndTalk();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("A", "B", false);
  sim_.Advance(35'000);
  Finish("pair_link_gone_drops");
}

TEST_F(PairTraceTest, ReanchorAfterAnAddressChange) {
  // K012-K014: A roams (its address changes; every association through it is gone at both ends) and its network
  // monitor says so; the call re-anchors once the links settle.
  ConnectAndTalk();
  sim_.Advance(1'000);
  Tally();
  net_.MoveEndpoint("A", "198.51.100.7");
  OnCallsOwner([&] { bridge_->OnLocalNetworkChanged(); });
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return LiveOn(LiveLinkKind::Direct) && sim_.ElapsedMs() > 3'000; }, 20'000))
      << sim_.Trace().Text();
  sim_.Advance(2'000);
  Finish("pair_reanchor_after_move");
}

// --- The relayed standby and TX-only ---------------------------------------------------------------------------------

TEST_F(PairTraceTest, RelayedStandbyAndItsFailover) {
  // K003 / K013: a direct call gets a relayed standby from its offerer 5 s in; when the direct path goes the call is
  // on the standby at once, both ends, no Reconnecting; the offerer's upgrade punch (3 s later) takes it back onto the
  // direct path once that is up again, and a relayed standby is kept behind it.
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  ConnectAndTalk();
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return a_.StandbyLinkKind() == LiveLinkKind::Relayed; }, 10'000))
      << sim_.Trace().Text();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("A", "B", false);
  sim_.Advance(2'000);
  EXPECT_EQ(a_.ActiveLinkKind(), LiveLinkKind::Relayed);
  Tally();
  net_.SetLinkUp("A", "B", true);
  sim_.Advance(10'000);
  Finish("pair_relayed_standby_failover");
}

TEST_F(PairTraceTest, TxOnlyEscalatesOntoACircuit) {
  // k3-4: A's frames go out, none come back (B is silent); the escalation builds a circuit under the live call and
  // moves onto it (make before break). The trigger is the engine's counters on real threads, so the test fires it
  // (EscalateTxOnlyForTest) at the time the check would.
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  PlaceAndStart();
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return DirectLive(); }, 5'000)) << sim_.Trace().Text();
  a_send_.Start();
  sim_.Advance(2'000);
  Tally();
  OnCallsOwner([&] { bridge_->EscalateTxOnlyForTest(kCall); });
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return LiveOn(LiveLinkKind::Relayed); }, 10'000)) << sim_.Trace().Text();
  b_send_.Start();
  sim_.Advance(2'000);
  Finish("pair_tx_only_escalation");
}

// --- live-sessions S5d step 0: the sequences no trace held yet (LS008 6: pinned before they move) ----------------

TEST_F(PairTraceTest, TheAnswerersKeyWaitEndsWhenTheKeyArrives) {
  // V015: A answers before the offerer's key reached it: it looks for the key every second, asking its inbox each
  // round; the key is stored during round 3 and the next look finds it: the answerer starts and connects.
  AnswerBeforeTheKey();
  sim_.Advance(2'500);
  ASSERT_TRUE(keys_.PutEpochKey(kCall, 2, live_sim::CallKey()));
  sim_.Note("A", "key epoch 2 stored");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return DirectLive(); }, 10'000)) << sim_.Trace().Text();
  a_send_.Start();
  b_send_.Start();
  sim_.Advance(1'000);
  Finish("pair_key_wait_arrives");
}

TEST_F(PairTraceTest, TheAnswerersKeyWaitGivesUp) {
  // V015: the key never comes: after its rounds (three here; 90 in the product) the wait gives up and the call's
  // connect fails (media_key_timeout), never stuck waiting.
  OnCallsOwner([&] { bridge_->SetMediaKeyInboxPollRoundsForTest(3); });
  AnswerBeforeTheKey();
  sim_.Advance(6'000);
  Finish("pair_key_wait_gives_up");
}

TEST_F(PairTraceTest, AMobilityClassFlipMidCall) {
  // K013: the pair's policy is its two mobility classes. A call on a circuit punches for a direct link (3 s in, then
  // 20 s after a miss); the peer turns Mobile: the punches stop (a mobile pair anchors on the relay); it turns
  // Stationary again: they start over. The NAT opens, the next punch lands, the call moves onto the direct link and
  // a relayed standby is kept behind it.
  UseMobilityPolicy();
  net_.SetNat("A", "B", SimNat::CircuitOnly);
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  ConnectAndTalk(20'000);
  EXPECT_EQ(a_.ActiveLinkKind(), LiveLinkKind::Relayed);
  sim_.Advance(9'000); // the first punch (3 s in) missed
  Tally();
  peer_class_ = MobilityClass::Mobile;
  OnCallsOwner([&] { bridge_->OnPathPolicyChanged(kCall); });
  sim_.Note("A", "B is Mobile now");
  sim_.Advance(30'000); // no punch (the second would have come 20 s after the miss)
  Tally();
  peer_class_ = MobilityClass::Stationary;
  OnCallsOwner([&] { bridge_->OnPathPolicyChanged(kCall); });
  sim_.Note("A", "B is Stationary again");
  net_.SetNat("A", "B", SimNat::Open);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return LiveOn(LiveLinkKind::Direct); }, 10'000)) << sim_.Trace().Text();
  sim_.Advance(10'000);
  Finish("pair_mobility_flip");
}

TEST_F(PairTraceTest, TheUpgradesPunchesRunOut) {
  // k3 / K013: a call on a circuit punches for a direct link 3, 20 and 60 s apart (each punch misses: the NAT never
  // opens), then stays on the relay.
  net_.SetNat("A", "B", SimNat::CircuitOnly);
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  ConnectAndTalk(20'000);
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(110'000);
  Finish("pair_upgrade_gives_up");
}

TEST_F(PairTraceTest, TheStandbysAsksRunOut) {
  // K003 / K013: a direct call asks a relayed standby 5, 20 and 60 s apart (no circuit to the peer each time), then
  // stops asking (a lost path re-anchors instead).
  ConnectAndTalk();
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(110'000);
  Finish("pair_standby_gives_up");
}

TEST_F(PairTraceTest, AReanchorOntoARelayedLink) {
  // k4: the direct link goes before any standby (no other link associated): Reconnecting; the offerer re-anchors and
  // reaches the peer over a circuit; the call moves there and is live. The upgrade is not armed after a re-anchor onto
  // a relayed link (CURRENT_STATE's open item, pinned as it is): the direct link comes back and nothing punches.
  net_.Connect("A", "B", SimLinkSpec{30, 0, 0}, SimPathKind::Relayed);
  ConnectAndTalk();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("A", "B", false);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return LiveOn(LiveLinkKind::Relayed); }, 20'000)) << sim_.Trace().Text();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("A", "B", true);
  sim_.Note("A", "the direct link is back");
  sim_.Advance(30'000);
  Finish("pair_reanchor_onto_relayed");
}

TEST_F(PairTraceTest, ATxOnlyEscalationWhoseCircuitFailsRestarts) {
  // k3-4: TX-only on a direct call with no circuit to the peer: the circuit under the call fails, so the call restarts
  // break before make (A detaches and begins the session again, insisting on a relayed link). While that reach runs,
  // B dials A again on the direct link (A's doorway answers it: the call's 1:1 path takes the hello); when A's reach
  // fails, the direct path that recovered meanwhile commits (B44: connected, not failed).
  a_.SetInboundHandler([this](LivePairConnectParams params, LiveInboundAnswer answer) {
    sim_.Owner().Post([this, params = std::move(params), answer = std::move(answer)]() mutable {
      LivePairCallbacks callbacks =
          bridge_->AcceptInbound(LiveInboundHello{params.session_id, params.media_epoch, params.peer_key});
      params.media_key = live_sim::CallKey(); // the doorway answers with the call's key
      answer(std::move(params), std::move(callbacks));
    });
  });
  PlaceAndStart();
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return DirectLive(); }, 5'000)) << sim_.Trace().Text();
  a_send_.Start();
  sim_.Advance(2'000);
  Tally();
  OnCallsOwner([&] { bridge_->EscalateTxOnlyForTest(kCall); });
  sim_.Note("A", "TX-only");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return a_.Connects() >= 1 && !a_.IsActive(); }, 10'000)) << sim_.Trace().Text();
  sim_.Advance(1'000); // A's restart is reaching for a relayed link
  LivePairConnectParams redial;
  redial.peer_key = "peerA";
  redial.session_id = kCall;
  redial.media_key = live_sim::CallKey();
  redial.frame_context = CallMediaPairContext(kCall);
  redial.offerer = true;
  LivePairCallbacks callbacks;
  callbacks.on_media = [this](uint8_t, const LiveFrameInfo&, const std::vector<uint8_t>& payload) {
    b_got_.Deliver(payload);
  };
  b_.ConnectAsync(
      redial, std::move(callbacks),
      [this](LiveTransportRoe connected) { sim_.Note("B", connected ? "redialed" : "redial failed"); }, 5'000);
  sim_.Note("B", "dials A again");
  sim_.Advance(10'000);
  b_send_.Start();
  sim_.Advance(2'000);
  Finish("pair_tx_only_restart");
}

} // namespace
} // namespace pp::calls
