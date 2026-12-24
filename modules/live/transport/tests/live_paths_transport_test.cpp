#include "live/transport/LivePairLegs.h"
#include "live/transport/LivePathsTransport.h"
#include "live/transport/LivePathPort.h"
#include "live/transport/LivePaths.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include "live/types/Names.h"

namespace pp::live {
namespace {

/** `runtime`'s live paths through Amp's port, timed on `clock` (the harness's). */
std::shared_ptr<LivePaths> PathsOn(pp::amp::AmpRuntime& runtime, const pp::adp::Clock& clock) {
  LivePaths::Options options;
  options.timer_clock = &clock;
  return LivePaths::Create(runtime.Guest(), AmpLivePathPort(runtime.Guest(), LivePathsTransport::Protocol()), options);
}

/**
 * One transport serves a device's calls in turn (LiveHost builds one per mesh; each call's
 * 1:1 path borrows it, V056). Its hang-up and detach name the call: a late stop of an ended call
 * must not say `bye` on, or tear down, the next call's leg (K014).
 */
class LivePathsTransportTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    harness_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("a", harness_->ma_a)));

    a_ = std::make_unique<LivePathsTransport>(PathsOn(*harness_->runtime_a, *harness_->clock),
                                              harness_->runtime_a->Guest(), *harness_->clock);
    b_ = std::make_unique<LivePairLegs>(PathsOn(*harness_->runtime_b, *harness_->clock), harness_->runtime_b->Guest(),
                                        *harness_->clock);
    a_->Start();
    b_->Start();
    b_->SetInboundHandler(AnswerInline([this](LivePairConnectParams& params, LivePairCallbacks& cbs) {
      params.media_key = key_;
      params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
      params.media_epoch = 1;
      params.offerer = false;
      cbs.on_connected = [this] { b_connected_.fetch_add(1, std::memory_order_acq_rel); };
      cbs.on_remote_ended = [this] { b_remote_ended_.fetch_add(1, std::memory_order_acq_rel); };
    }));
  }

  void TearDown() override {
    if (a_) {
      a_->Stop();
    }
    b_->Stop();
    a_.reset();
    b_.reset();
    harness_.reset();
  }

  /** Connect `session_id` from A and wait until both ends carry its media. */
  void Connect(const std::string& session_id, const int b_connects) {
    LivePairConnectParams params;
    params.peer_key = "b";
    params.session_id = session_id;
    params.media_epoch = 1;
    params.media_key = key_;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.offerer = true;
    std::optional<bool> ok;
    a_->ConnectAsync(params, {}, [&ok](LiveTransportRoe r) { ok = static_cast<bool>(r); }, 5000);
    harness_->PumpUntil([&] { return ok.has_value() && b_connected_.load(std::memory_order_acquire) >= b_connects; });
    ASSERT_TRUE(ok.value_or(false)) << session_id;
    ASSERT_EQ(a_->Phase(), LivePairSessionPhase::MediaReady) << session_id;
    ASSERT_EQ(b_->Phase(), LivePairSessionPhase::MediaReady) << session_id;
  }

  const ByteVector key_ = ByteVector(32, 0x5a);
  std::unique_ptr<mesh::test::AmpMeshHarness> harness_;
  std::unique_ptr<LivePathsTransport> a_;
  std::unique_ptr<LivePairLegs> b_;
  std::atomic<int> b_connected_{0};
  std::atomic<int> b_remote_ended_{0};
};

TEST_F(LivePathsTransportTest, LateHangUpOfAnEndedSessionLeavesTheNextSessionsLinkAlone) {
  Connect("call-first", 1);
  a_->HangUp("call-first");
  harness_->PumpUntil([&] { return b_remote_ended_.load(std::memory_order_acquire) >= 1; });
  ASSERT_EQ(b_remote_ended_.load(), 1);
  ASSERT_EQ(b_->Phase(), LivePairSessionPhase::Idle);

  Connect("call-second", 2);

  // The first call's path stops again, late (its own stop, after the device moved on).
  a_->HangUp("call-first");
  a_->Detach("call-first");
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(b_remote_ended_.load(), 1) << "no bye reached the second call";
  EXPECT_EQ(a_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(a_->ActiveParams().session_id, "call-second");
  EXPECT_TRUE(a_->SendAudio({0x01, 0x02}, 1));

  // The second call's own hang-up still ends it for the peer.
  a_->HangUp("call-second");
  harness_->PumpUntil([&] { return b_remote_ended_.load(std::memory_order_acquire) >= 2; });
  EXPECT_EQ(b_remote_ended_.load(), 2);
  EXPECT_EQ(a_->Phase(), LivePairSessionPhase::Idle);
}

// A call that never had media on this transport has nothing to hang up: the live call is kept.
TEST_F(LivePathsTransportTest, HangUpOrDetachOfAnUnknownSessionDropsNothing) {
  Connect("call-live", 1);
  a_->HangUp("call-other");
  a_->Detach("call-other");
  a_->HangUp({});
  a_->Detach({});
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(b_remote_ended_.load(), 0);
  EXPECT_EQ(a_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_->Phase(), LivePairSessionPhase::MediaReady);
}

// The wire as released peers see it: the call's protocol id on the mesh's live paths, its control (reliable, held hot,
// no read timeout) and its media (best effort, no read timeout) by class.
/** The harness's clock, counting who reads it: live's ticks and link events all do. */
class CountingClock final : public pp::adp::Clock {
public:
  explicit CountingClock(const pp::adp::Clock& clock) : clock_(clock) {}
  int64_t NowMs() const override {
    reads.fetch_add(1, std::memory_order_acq_rel);
    return clock_.NowMs();
  }
  mutable std::atomic<int> reads{0};

private:
  const pp::adp::Clock& clock_;
};

// LiveHost::ReleaseTransport drops the transport, as every stop of the mesh does, and a start or an attach that replaces
// its stack: nothing of live runs on the lane after it, not a tick, not for a link that drops.
TEST_F(LivePathsTransportTest, AReleasedTransportRunsNothingOnTheLane) {
  const auto drive = [this](const int seconds) {
    for (int i = 0; i < seconds * 10; ++i) {
      harness_->clock->Advance(100);
      harness_->PumpBoth();
    }
  };
  CountingClock first(*harness_->clock);
  a_->Stop();
  a_ = std::make_unique<LivePathsTransport>(PathsOn(*harness_->runtime_a, first), harness_->runtime_a->Guest(), first);
  a_->Start();
  Connect("call:1", 1);
  int before = first.reads.load();
  drive(2);
  ASSERT_GT(first.reads.load(), before) << "its ticks run while it is there";

  a_.reset(); // no Stop first: the release alone
  before = first.reads.load();
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b"), 0u);
  drive(60); // past every heartbeat, the silence windows and the reconnect window
  EXPECT_EQ(first.reads.load(), before) << "something of the released transport still ran";

  // Its successor on the same lane is the only one that runs, and goes the same way.
  CountingClock second(*harness_->clock);
  a_ =
      std::make_unique<LivePathsTransport>(PathsOn(*harness_->runtime_a, second), harness_->runtime_a->Guest(), second);
  a_->Start();
  Connect("call:2", 2);
  drive(2);
  EXPECT_GT(second.reads.load(), 0);
  EXPECT_EQ(first.reads.load(), before);
  a_.reset();
  const int second_before = second.reads.load();
  harness_->stack_a->Stop(); // the stack goes only after what holds it
  drive(5);
  EXPECT_EQ(second.reads.load(), second_before);
}

TEST(LivePathsTransportWireTest, TheCallsProtocolIsTheReleasedOne) {
  const LivePathProtocol protocol = LivePathsTransport::Protocol();
  EXPECT_EQ(protocol.protocol_id, "/pp/realtime/1.0.0");
  EXPECT_TRUE(IsLivePathProtocol(protocol));
  ASSERT_EQ(protocol.policies.size(), 2u);
  const pp::amp::ChannelPolicy& control = protocol.policies[0];
  EXPECT_EQ(control.cls, pp::amp::ChannelClass::RealtimeControl);
  EXPECT_FALSE(control.read_once);
  EXPECT_EQ(control.max_message_bytes, pp::amp::AmpChannelLimits::kMaxChatStreamJsonBytes);
  EXPECT_EQ(control.read_timeout, std::chrono::milliseconds(0));
  EXPECT_EQ(control.keepalive, pp::amp::KeepaliveTier::Hot);
  const pp::amp::ChannelPolicy& media = protocol.policies[1];
  EXPECT_EQ(media.cls, pp::amp::ChannelClass::Realtime);
  EXPECT_FALSE(media.read_once);
  EXPECT_EQ(media.max_message_bytes, pp::amp::AmpChannelLimits::kMaxCallMediaFrameBytes);
  EXPECT_EQ(media.read_timeout, std::chrono::milliseconds(0));
  EXPECT_EQ(media.keepalive, pp::amp::KeepaliveTier::None);
  // The mesh's own (what its lab and harnesses run): the same policies.
  const pp::amp::PortPolicies mesh_policies = LivePathPolicies();
  ASSERT_EQ(mesh_policies.size(), 2u);
  EXPECT_EQ(mesh_policies[0].cls, control.cls);
  EXPECT_EQ(mesh_policies[1].cls, media.cls);
}

} // namespace
} // namespace pp::live
