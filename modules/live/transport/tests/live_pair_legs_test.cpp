// A 1:1 call's session on the live paths (LivePairLegs): hello and its answer, the dual-dial glare, busy, bye,
// the frames sealed under the call's key, the leg's lifecycle. Two Amp runtimes on the mesh's VirtualClock harness,
// each with its legs on its own live paths (Amp's port). The paths' mechanics — migration, standby, failover, silence,
// rebind, the reconnect window — are the live paths', tested in live_paths_test and live_path_migration_test.
#include "live/transport/LivePairLegs.h"
#include "live/transport/LivePathsTransport.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "live/transport/LivePathPort.h"
#include "live/transport/LivePaths.h"
#include "mesh/types/MediaChannel.h"
#include "mesh/testing/lane_held.h"
#include "mesh/testing/mesh_harness_support.h"
#include "mesh/testing/mesh_test_harness.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>
#include <type_traits>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

struct LinkCompletion {
  std::atomic<bool> finished{false};
  pp::Roe<void> result = pp::Error("pending");
  /** A connect's code (LiveTransportErr::Ok on success or for a migration result). */
  LiveTransportErr code = LiveTransportErr::Ok;

  /** Takes a connect's coded result or a migration's plain one. */
  auto Fn() {
    return [this](auto r) {
      if constexpr (std::is_same_v<decltype(r), LiveTransportRoe>) {
        code = r ? LiveTransportErr::Ok : r.error().GetCode();
      }
      result = r ? pp::Roe<void>() : pp::Roe<void>(pp::Error(r.error().message));
      finished.store(true, std::memory_order_release);
    };
  }

  template <typename Harness>
  void PumpUntilDone(Harness& harness, const size_t max_rounds = 2000) {
    harness.PumpUntil([this] { return finished.load(std::memory_order_acquire); }, max_rounds);
    ASSERT_TRUE(finished.load(std::memory_order_acquire)) << "leg completion timed out";
  }
};

/** Legs on `runtime`: its live paths through Amp's port, timed on `clock` (the harness's). */
std::unique_ptr<LivePairLegs> MakeLegs(pp::amp::AmpRuntime& runtime, const pp::adp::Clock& clock) {
  LivePaths::Options options;
  options.timer_clock = &clock;
  return std::make_unique<LivePairLegs>(
      LivePaths::Create(runtime.Guest(), AmpLivePathPort(runtime.Guest(), LivePathsTransport::Protocol()), options),
      runtime.Guest(), clock);
}

class LivePairLegsTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);

    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    harness_ = std::move(*created);

    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("a", harness_->ma_a)));

    a_call_ = MakeLegs(*harness_->runtime_a, *harness_->clock);
    b_call_ = MakeLegs(*harness_->runtime_b, *harness_->clock);
    a_call_->Start();
    b_call_->Start();
  }

  void TearDown() override {
    a_call_->Stop();
    b_call_->Stop();
    a_call_.reset();
    b_call_.reset();
    harness_.reset();
  }

  /**
   * Pumps until `done` while `budget` of the harness's virtual clock passes, 5 ms a round: the legs are given that
   * clock as their timer clock (and Amp's 50 ms housekeeping runs on it), so no real time needs to pass.
   */
  bool PumpVirtualUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget) {
    constexpr int64_t kRoundMs = 5;
    for (int64_t passed = 0; !done() && passed < budget.count(); passed += kRoundMs) {
      harness_->PumpBoth(); // advances the clock 1 ms
      harness_->clock->Advance(kRoundMs - 1);
    }
    return done();
  }

  std::unique_ptr<mesh::test::AmpMeshHarness> harness_;
  std::unique_ptr<LivePairLegs> a_call_;
  std::unique_ptr<LivePairLegs> b_call_;
};

TEST_F(LivePairLegsTest, HelloAndEncryptedAudioRoundTrip) {
  const std::string session_id = "call-amp-duplex";
  ByteVector media_key(32, 0x42);

  std::mutex mu;
  std::condition_variable cv;
  bool connected = false;
  bool got_audio = false;
  std::vector<uint8_t> received;

  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] {
      std::lock_guard lock(mu);
      connected = true;
      cv.notify_one();
    };
    cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
      std::lock_guard lock(mu);
      received = opus;
      got_audio = true;
      cv.notify_one();
    };
  }));

  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  LivePairCallbacks cbs;
  std::atomic<bool> offerer_connected{false};
  cbs.on_connected = [&] {
    offerer_connected.store(true, std::memory_order_release);
    cv.notify_one();
  };

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 5000);
  ASSERT_TRUE(leg_id);

  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;

  harness_->PumpUntil([&] { return connected && offerer_connected.load(std::memory_order_acquire); });
  ASSERT_TRUE(connected);
  ASSERT_TRUE(offerer_connected.load(std::memory_order_acquire));

  const std::vector<uint8_t> opus = {0xde, 0xad, 0xbe, 0xef};
  auto sent = a_call_->SendAudio(leg_id, opus, 1, 0);
  ASSERT_TRUE(sent) << sent.error().message;

  harness_->PumpUntil([&] { return got_audio; });
  EXPECT_EQ(received, opus);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Direct);
  EXPECT_EQ(b_call_->ActiveLinkKind(), LiveLinkKind::Direct);
  // Call details' link figures: the association the call is bound on (hello went out Reliable).
  const LiveLinkCounters link = a_call_->ActiveLinkCounters();
  EXPECT_TRUE(link.available);
  EXPECT_GT(link.reliable_sent, 0u);
  EXPECT_GE(link.srtt_ms, 0);

  a_call_->DetachLink(leg_id);
  harness_->PumpBoth();
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
  EXPECT_FALSE(a_call_->IsLinkActive(leg_id));
  EXPECT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Unknown);
  EXPECT_FALSE(a_call_->ActiveLinkCounters().available);
}

// Stop is idempotent: the destructor's Stop must not touch the runtime again. A second stop of the old owner's serving
// dropped the replacement owner's (and after MeshHost::Stop it locked a freed runtime mutex — a call probe's teardown
// hang, 2026-09-25).
TEST_F(LivePairLegsTest, DestroyAfterStopKeepsReplacementHandler) {
  auto old_b = std::move(b_call_);
  old_b->Stop();
  b_call_ = MakeLegs(*harness_->runtime_b, *harness_->clock);
  b_call_->Start();
  old_b.reset();

  const std::string session_id = "call-replaced-owner";
  ByteVector media_key(32, 0x24);
  std::atomic<bool> answerer_connected{false};
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] { answerer_connected.store(true, std::memory_order_release); };
  }));

  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;
  LinkCompletion leg_done;
  ASSERT_TRUE(a_call_->StartLink(params, {}, leg_done.Fn(), 3000));
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  harness_->PumpUntil([&] { return answerer_connected.load(std::memory_order_acquire); });
  EXPECT_TRUE(answerer_connected.load(std::memory_order_acquire));
}

// The callbacks on_connected / on_finished run on the Amp lane; the transport and the bridge re-enter the legs from
// those callbacks (PrimaryLinkId / IsActive). The legs must not hold their own (non-recursive) mutex while invoking
// them, or the lane deadlocks.
TEST_F(LivePairLegsTest, CallbacksMayReenterTheLegs) {
  const std::string session_id = "call-amp-reenter";
  ByteVector media_key(32, 0x24);

  std::atomic<bool> b_connected{false};
  std::atomic<bool> b_active_in_cb{false};
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] {
      b_active_in_cb.store(b_call_->IsActive(), std::memory_order_release);
      b_connected.store(true, std::memory_order_release);
    };
  }));

  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  LivePairCallbacks cbs;
  std::atomic<bool> a_connected{false};
  std::atomic<bool> a_active_in_cb{false};
  cbs.on_connected = [&] {
    a_active_in_cb.store(a_call_->IsActive(), std::memory_order_release);
    a_connected.store(true, std::memory_order_release);
  };

  LinkCompletion leg_done;
  LiveLinkId leg_in_finished{};
  auto inner = leg_done.Fn();
  const LiveLinkId leg_id = a_call_->StartLink(
      params, std::move(cbs),
      [&, inner](LiveTransportRoe result) mutable {
        // Mirrors LivePathsTransport::ConnectAsync, which calls PrimaryLinkId() here.
        leg_in_finished = a_call_->PrimaryLinkId();
        inner(std::move(result));
      },
      5000);
  ASSERT_TRUE(leg_id);

  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  EXPECT_EQ(leg_in_finished.value, leg_id.value);

  harness_->PumpUntil(
      [&] { return a_connected.load(std::memory_order_acquire) && b_connected.load(std::memory_order_acquire); });
  ASSERT_TRUE(a_connected.load(std::memory_order_acquire));
  ASSERT_TRUE(b_connected.load(std::memory_order_acquire));
  EXPECT_TRUE(a_active_in_cb.load(std::memory_order_acquire));
  EXPECT_TRUE(b_active_in_cb.load(std::memory_order_acquire));

  a_call_->DetachLink(leg_id);
  harness_->PumpBoth();
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
}

// k3-0: a second hello for a live call (a migrate hello to a peer without migration, or a stray
// retry) is refused on its own channel — it used to evict the live inbound control channel first,
// whose Close reached the peer and failed the call. It is held first, while the live path holds
// (a redialing peer's old set ends meanwhile), and refused once the hold is over.
TEST_F(LivePairLegsTest, SecondHelloForALiveSessionLeavesTheSessionAlone) {
  const std::string session_id = "call-amp-second-hello";
  ByteVector media_key(32, 0x5a);
  std::atomic<bool> b_connected{false};
  std::atomic<int> b_failed{0};
  std::atomic<int> b_audio{0};
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] { b_connected.store(true, std::memory_order_release); };
    cbs.on_failed = [&](const LiveTransportFailure&) { b_failed.fetch_add(1); };
    cbs.on_audio = [&](const std::vector<uint8_t>&) { b_audio.fetch_add(1); };
  }));
  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;
  std::atomic<int> a_failed{0};
  LivePairCallbacks cbs;
  cbs.on_failed = [&](const LiveTransportFailure&) { a_failed.fetch_add(1); };
  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 5000);
  ASSERT_TRUE(leg_id);
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  harness_->PumpUntil([&] { return b_connected.load(std::memory_order_acquire); });
  ASSERT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);

  // A raw second control channel carrying a hello for the same call.
  std::optional<uint32_t> extra;
  harness_->runtime_a->OpenChannel("b", kLivePairProtocolId, pp::amp::CallMediaControlChannelPolicy(),
                                   [&](const pp::amp::ChannelRoe& ch) {
                                     if (ch.isOk()) {
                                       extra = ch.value();
                                     }
                                   });
  harness_->PumpUntil([&] {
    const auto link = harness_->runtime_a->ConnectedLinkFor("b");
    return extra.has_value() && link &&
           harness_->runtime_a->GetChannelState(*link, *extra) == pp::amp::ChannelState::Open;
  });
  ASSERT_TRUE(extra.has_value());
  std::mutex mu;
  std::string reply;
  auto session = harness_->runtime_a->BindChannel("b", *extra, pp::amp::CallMediaControlChannelPolicy(),
                                                  [&](Roe<std::vector<uint8_t>> body) {
                                                    if (body) {
                                                      std::lock_guard lock(mu);
                                                      reply.assign(body->begin(), body->end());
                                                    }
                                                    return true;
                                                  });
  ASSERT_NE(session, nullptr);
  const std::string hello =
      R"({"v":1,"type":"hello","call_id":")" + session_id + R"(","media_epoch":1,"role":"offerer"})";
  ASSERT_TRUE(session->Send(std::vector<uint8_t>(hello.begin(), hello.end())));
  for (int i = 0; i < 1000; ++i) { // the hold, while the live call keeps going
    {
      std::lock_guard lock(mu);
      if (!reply.empty()) {
        break;
      }
    }
    harness_->clock->Advance(10);
    harness_->PumpBoth();
  }
  {
    std::lock_guard lock(mu);
    EXPECT_NE(reply.find(R"("ok":false)"), std::string::npos) << reply;
  }
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }

  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady) << "the live call survived";
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(a_failed.load(), 0);
  EXPECT_EQ(b_failed.load(), 0);
  ASSERT_TRUE(static_cast<bool>(a_call_->SendAudio(leg_id, {1, 2, 3}, 1, 0)));
  harness_->PumpUntil([&] { return b_audio.load() > 0; });
  EXPECT_GT(b_audio.load(), 0) << "and media still flows on its channels";
}

// The on_media callback must carry the wire seq/mark. With seq always 0 the playout jitter buffer treated every frame
// as a duplicate and audio was 100% packet-loss concealment ("杂音"). V066: and the capture time and the sender instance
// it is on — the receiver schedules playout by them (seq is no clock).
TEST_F(LivePairLegsTest, OnMediaCarriesSeqMarkAndCaptureTime) {
  const std::string session_id = "call-amp-seq";
  ByteVector media_key(32, 0x66);
  std::atomic<bool> b_connected{false};
  std::mutex mu;
  std::vector<LiveFrameInfo> seen;
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] { b_connected.store(true, std::memory_order_release); };
    cbs.on_media = [&](uint8_t channel, const LiveFrameInfo& info, const std::vector<uint8_t>&) {
      std::lock_guard lock(mu);
      if (channel == 0) {
        seen.push_back(info);
      }
    };
  }));
  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;
  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, {}, leg_done.Fn(), 5000);
  ASSERT_TRUE(leg_id);
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  harness_->PumpUntil([&] { return b_connected.load(std::memory_order_acquire); });

  const std::vector<uint8_t> opus = {7, 7, 7};
  constexpr uint64_t kInstance = 0x5eed;
  for (uint32_t seq = 41; seq <= 45; ++seq) {
    // A 2 s pause before the last one: its capture time jumps, its seq does not.
    const uint32_t capture_ts = 0xFFFFFF00u + seq * 40 + (seq == 45 ? 2000 : 0);
    ASSERT_TRUE(static_cast<bool>(
        a_call_->SendMedia(leg_id, mesh::kMediaChannelAudio, opus, seq, seq == 41 ? 1 : 0, kInstance, capture_ts)));
    harness_->PumpBoth();
  }
  harness_->PumpUntil([&] {
    std::lock_guard lock(mu);
    return seen.size() >= 5;
  });
  std::lock_guard lock(mu);
  ASSERT_EQ(seen.size(), 5u);
  for (size_t i = 0; i < seen.size(); ++i) {
    const uint32_t seq = 41u + static_cast<uint32_t>(i);
    EXPECT_EQ(seen[i].seq, seq);
    EXPECT_EQ(seen[i].mark, i == 0 ? 1 : 0);
    EXPECT_EQ(seen[i].instance, kInstance);
    EXPECT_EQ(seen[i].capture_ts, 0xFFFFFF00u + seq * 40 + (seq == 45 ? 2000u : 0u)) << "seq " << seq;
  }
}

TEST_F(LivePairLegsTest, DetachUnblocksConnectWait) {
  // B holds its answer (a key that never lands in time): A's Detach must still finish the leg.
  const std::string session_id = "call-amp-detach-wait";
  ByteVector media_key(32, 0x11);
  std::atomic<bool> b_stalled{false};
  auto held_answer = std::make_shared<LiveInboundAnswer>();

  b_call_->SetInboundHandler([held_answer, &b_stalled](LivePairConnectParams /*params*/, LiveInboundAnswer answer) {
    *held_answer = std::move(answer); // not answered while the test runs
    b_stalled.store(true, std::memory_order_release);
  });

  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, {}, leg_done.Fn(), 15000);
  ASSERT_TRUE(leg_id);

  (void)PumpVirtualUntil(
      [&] {
        return b_stalled.load(std::memory_order_acquire) && a_call_->Phase() == LivePairSessionPhase::HelloOutbound;
      },
      std::chrono::milliseconds(5000));
  ASSERT_TRUE(b_stalled.load(std::memory_order_acquire));
  ASSERT_EQ(a_call_->Phase(), LivePairSessionPhase::HelloOutbound);
  ASSERT_FALSE(leg_done.finished.load(std::memory_order_acquire));

  a_call_->DetachLink(leg_id);
  (void)PumpVirtualUntil([&] { return leg_done.finished.load(std::memory_order_acquire); }, std::chrono::seconds(2));

  ASSERT_TRUE(leg_done.finished.load(std::memory_order_acquire));
  EXPECT_FALSE(leg_done.result);
  EXPECT_EQ(leg_done.result.error().message, "call-media aborted");
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
}

TEST_F(LivePairLegsTest, HelloAndEncryptedVideoRoundTripOver16KiB) {
  const std::string session_id = "call-amp-video";
  ByteVector media_key(32, 0x42);

  std::mutex mu;
  std::condition_variable cv;
  bool connected = false;
  bool got_video = false;
  std::vector<uint8_t> received;
  uint8_t received_ch = 255;

  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] {
      std::lock_guard lock(mu);
      connected = true;
      cv.notify_one();
    };
    cbs.on_media = [&](uint8_t channel, const LiveFrameInfo&, const std::vector<uint8_t>& payload) {
      std::lock_guard lock(mu);
      received_ch = channel;
      received = payload;
      got_video = true;
      cv.notify_one();
    };
  }));

  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  LivePairCallbacks cbs;
  std::atomic<bool> offerer_connected{false};
  cbs.on_connected = [&] {
    offerer_connected.store(true, std::memory_order_release);
    cv.notify_one();
  };

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 5000);
  ASSERT_TRUE(leg_id);
  leg_done.PumpUntilDone(*harness_);

  harness_->PumpUntil([&] { return connected && offerer_connected.load(std::memory_order_acquire); });

  const std::vector<uint8_t> au(20 * 1024, 0x5a);
  auto sent = a_call_->SendMedia(leg_id, 1, au, 1, 1);
  ASSERT_TRUE(sent) << sent.error().message;

  harness_->PumpUntil([&] { return got_video; });
  EXPECT_EQ(received_ch, 1);
  EXPECT_EQ(received, au);

  a_call_->DetachLink(leg_id);
  harness_->PumpBoth();
}

TEST_F(LivePairLegsTest, FailAfterDetachDoesNotCallOnFailed) {
  const std::string session_id = "call-amp-fail-after-detach";
  ByteVector media_key(32, 0x33);
  std::atomic<int> local_failed{0};

  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks&) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
  }));

  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;
  LivePairCallbacks cbs;
  cbs.on_failed = [&](const LiveTransportFailure&) { local_failed.fetch_add(1); };

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, std::move(cbs), leg_done.Fn(), 5000);
  ASSERT_TRUE(leg_id);
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result);
  ASSERT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);

  a_call_->DetachLink(leg_id);
  harness_->PumpBoth();
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
  harness_->PumpBoth();
  EXPECT_EQ(local_failed.load(), 0);
}

TEST_F(LivePairLegsTest, ConnectTimeoutReturnsIdle) {
  ASSERT_TRUE(static_cast<bool>(
      harness_->runtime_a->RegisterEndpoint("blackhole", "/ip4/10.0.0.99/udp/59999/adp/2/p2p/QmBob")));

  LivePairConnectParams params;
  params.peer_key = "blackhole";
  params.session_id = "call-amp-connect-timeout";
  params.media_epoch = 1;
  params.media_key = ByteVector(32, 0x44);
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  LinkCompletion leg_done;
  const LiveLinkId leg_id = a_call_->StartLink(params, {}, leg_done.Fn(), 400);
  ASSERT_TRUE(leg_id);
  // The connect deadline is on the timer clock (here the runtime's virtual one): not before it ...
  EXPECT_FALSE(PumpVirtualUntil([&] { return leg_done.finished.load(std::memory_order_acquire); },
                                std::chrono::milliseconds(300)));
  // ... and soon after it (the io tick that checks it runs every 50 ms).
  ASSERT_TRUE(PumpVirtualUntil([&] { return leg_done.finished.load(std::memory_order_acquire); },
                               std::chrono::milliseconds(200)));

  EXPECT_FALSE(leg_done.result);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
  EXPECT_FALSE(a_call_->IsLinkActive(leg_id));
}

TEST_F(LivePairLegsTest, ClearInboundHandlerRejectsLateInbound) {
  const std::string session_id = "call-amp-handler-cleared";
  ByteVector media_key(32, 0x55);

  a_call_->ClearInboundHandler();

  LivePairConnectParams params;
  params.peer_key = "a";
  params.session_id = session_id;
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  params.offerer = true;

  LinkCompletion leg_done;
  const LiveLinkId leg_id = b_call_->StartLink(params, {}, leg_done.Fn(), 3000);
  ASSERT_TRUE(leg_id);
  (void)PumpVirtualUntil([&] { return leg_done.finished.load(std::memory_order_acquire); },
                         std::chrono::milliseconds(6000));
  ASSERT_TRUE(leg_done.finished.load(std::memory_order_acquire));

  EXPECT_FALSE(leg_done.result);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
  EXPECT_FALSE(a_call_->IsLinkActive(leg_id));
}

TEST_F(LivePairLegsTest, ConnectDetachKCycleNoHang) {
  constexpr int kCycles = 5;
  const ByteVector media_key(32, 0x42);

  for (int cycle = 0; cycle < kCycles; ++cycle) {
    const std::string session_id = "call-amp-kcycle-" + std::to_string(cycle);
    std::mutex mu;
    std::condition_variable cv;
    bool connected = false;
    bool got_audio = false;

    b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
      params.media_key = media_key;
      params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
      params.session_id = session_id;
      params.media_epoch = 1;
      params.offerer = false;
      cbs.on_connected = [&] {
        std::lock_guard lock(mu);
        connected = true;
        cv.notify_one();
      };
      cbs.on_audio = [&](const std::vector<uint8_t>&) {
        std::lock_guard lock(mu);
        got_audio = true;
        cv.notify_one();
      };
    }));

    LivePairConnectParams params;
    params.peer_key = "b";
    params.session_id = session_id;
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.media_epoch = 1;
    params.offerer = true;

    LivePairCallbacks cbs;
    cbs.on_connected = [&] {
      std::lock_guard lock(mu);
      connected = true;
      cv.notify_one();
    };

    LinkCompletion leg_done;
    const LiveLinkId leg_id = a_call_->StartLink(params, cbs, leg_done.Fn(), 5000);
    ASSERT_TRUE(leg_id) << "cycle " << cycle;
    leg_done.PumpUntilDone(*harness_);

    harness_->PumpUntil([&] { return connected; });

    const std::vector<uint8_t> opus = {static_cast<uint8_t>(0x10 + cycle)};
    ASSERT_TRUE(a_call_->SendAudio(leg_id, opus, 1, 0)) << "cycle " << cycle;

    harness_->PumpUntil([&] { return got_audio; });

    a_call_->DetachLink(leg_id);
    b_call_->DetachAll();
    harness_->PumpBoth();
    EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle) << "cycle " << cycle;
    EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::Idle) << "cycle " << cycle;
  }
}

TEST_F(LivePairLegsTest, DualDialExactlyOneAdoptEachSide) {
  const std::string session_id = "call-dual-dial";
  ByteVector media_key(32, 0x66);

  std::mutex mu;
  bool a_got_audio = false;
  bool b_got_audio = false;
  std::vector<uint8_t> a_received;
  std::vector<uint8_t> b_received;

  a_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
      std::lock_guard lock(mu);
      a_received = opus;
      a_got_audio = true;
    };
  }));
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
      std::lock_guard lock(mu);
      b_received = opus;
      b_got_audio = true;
    };
  }));

  // Warm a single underlay (A→B), then alias it on B as "a". Mesh election ([A026]) keeps
  // one Connected PeerLink per PeerId; dual call-media opens share that mux (channel glare).
  // Ownership canary ([A027]): TearDown/CloseQuiet under dual open must not UAF.
  std::atomic<bool> a_assoc{false};
  harness_->runtime_a->EnsureAssociation(
      "b", [&](pp::amp::LinkRoe r) { a_assoc.store(static_cast<bool>(r), std::memory_order_release); });
  harness_->PumpUntil([&] { return a_assoc.load(std::memory_order_acquire); }, 2000);
  ASSERT_TRUE(a_assoc.load(std::memory_order_acquire));
  harness_->runtime_b->EnsureAssociation("a", {});
  harness_->PumpUntil([&] { return harness_->runtime_b->IsConnected("a"); }, 2000);
  ASSERT_TRUE(harness_->runtime_b->IsConnected("a"));
  ASSERT_TRUE(harness_->runtime_a->IsConnected("b"));

  LivePairConnectParams a_params;
  a_params.peer_key = "b";
  a_params.session_id = session_id;
  a_params.media_epoch = 1;
  a_params.media_key = media_key;
  a_params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  a_params.offerer = true;

  LivePairConnectParams b_params;
  b_params.peer_key = "a";
  b_params.session_id = session_id;
  b_params.media_epoch = 1;
  b_params.media_key = media_key;
  b_params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  b_params.offerer = true;

  LivePairCallbacks a_cbs;
  a_cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
    std::lock_guard lock(mu);
    a_received = opus;
    a_got_audio = true;
  };
  LivePairCallbacks b_cbs;
  b_cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
    std::lock_guard lock(mu);
    b_received = opus;
    b_got_audio = true;
  };

  auto a_done = std::make_shared<LinkCompletion>();
  auto b_done = std::make_shared<LinkCompletion>();
  const LiveLinkId a_leg = a_call_->StartLink(a_params, std::move(a_cbs), a_done->Fn(), 8000);
  const LiveLinkId b_leg = b_call_->StartLink(b_params, std::move(b_cbs), b_done->Fn(), 8000);
  ASSERT_TRUE(a_leg);
  ASSERT_TRUE(b_leg);

  harness_->PumpUntil(
      [&] {
        return a_done->finished.load(std::memory_order_acquire) && b_done->finished.load(std::memory_order_acquire) &&
               a_call_->Phase() == LivePairSessionPhase::MediaReady &&
               b_call_->Phase() == LivePairSessionPhase::MediaReady;
      },
      20000);

  ASSERT_TRUE(a_done->finished.load(std::memory_order_acquire));
  ASSERT_TRUE(b_done->finished.load(std::memory_order_acquire));
  ASSERT_TRUE(a_done->result) << a_done->result.error().message;
  ASSERT_TRUE(b_done->result) << b_done->result.error().message;
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_TRUE(a_call_->IsLinkActive(a_leg));
  EXPECT_TRUE(b_call_->IsLinkActive(b_leg));

  const std::vector<uint8_t> a_opus = {0xa1, 0xa2};
  const std::vector<uint8_t> b_opus = {0xb1, 0xb2};
  ASSERT_TRUE(a_call_->SendAudio(a_leg, a_opus, 1, 0));
  ASSERT_TRUE(b_call_->SendAudio(b_leg, b_opus, 1, 0));
  harness_->PumpUntil([&] { return a_got_audio && b_got_audio; }, 1000);
  EXPECT_EQ(a_received, b_opus);
  EXPECT_EQ(b_received, a_opus);

  a_call_->DetachLink(a_leg);
  b_call_->DetachLink(b_leg);
  harness_->PumpBoth();
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::Idle);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::Idle);
}

/** Regression: after inbound wins MediaReady, a late/yielded outbound must not TearDown the bundle. */
TEST_F(LivePairLegsTest, YieldedOutboundFailureKeepsInboundMediaReady) {
  const std::string session_id = "call-yield-keep-inbound";
  ByteVector media_key(32, 0x71);

  std::mutex mu;
  bool b_got_audio = false;
  std::vector<uint8_t> b_received;

  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_audio = [&](const std::vector<uint8_t>& opus) {
      std::lock_guard lock(mu);
      b_received = opus;
      b_got_audio = true;
    };
  }));

  std::atomic<bool> a_assoc{false};
  harness_->runtime_a->EnsureAssociation(
      "b", [&](pp::amp::LinkRoe r) { a_assoc.store(static_cast<bool>(r), std::memory_order_release); });
  harness_->PumpUntil([&] { return a_assoc.load(std::memory_order_acquire); }, 2000);
  ASSERT_TRUE(a_assoc.load(std::memory_order_acquire));
  harness_->runtime_b->EnsureAssociation("a", {});
  harness_->PumpUntil([&] { return harness_->runtime_b->IsConnected("a"); }, 2000);
  ASSERT_TRUE(harness_->runtime_b->IsConnected("a"));

  LivePairConnectParams a_params;
  a_params.peer_key = "b";
  a_params.session_id = session_id;
  a_params.media_epoch = 1;
  a_params.media_key = media_key;
  a_params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  a_params.offerer = true;

  auto a_done = std::make_shared<LinkCompletion>();
  const LiveLinkId a_leg = a_call_->StartLink(a_params, {}, a_done->Fn(), 8000);
  ASSERT_TRUE(a_leg);

  harness_->PumpUntil(
      [&] {
        return a_done->finished.load(std::memory_order_acquire) &&
               a_call_->Phase() == LivePairSessionPhase::MediaReady &&
               b_call_->Phase() == LivePairSessionPhase::MediaReady;
      },
      20000);
  ASSERT_TRUE(a_done->result) << a_done->result.error().message;
  ASSERT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  ASSERT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);

  // Second StartLink on the same call_id (simulates late dual-dial / Connect retry) must adopt
  // the live inbound winner — not TearDown MediaReady when a yielded outbound open fails.
  auto late = std::make_shared<LinkCompletion>();
  const LiveLinkId late_leg = a_call_->StartLink(a_params, {}, late->Fn(), 2000);
  ASSERT_TRUE(late_leg);
  harness_->PumpUntil([&] { return late->finished.load(std::memory_order_acquire); }, 5000);
  ASSERT_TRUE(late->finished.load(std::memory_order_acquire));
  EXPECT_TRUE(late->result) << late->result.error().message;
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_TRUE(a_call_->IsLinkActive(late_leg));

  const std::vector<uint8_t> opus = {0xc1, 0xc2};
  ASSERT_TRUE(a_call_->SendAudio(late_leg, opus, 1, 0));
  harness_->PumpUntil([&] { return b_got_audio; }, 1000);
  EXPECT_EQ(b_received, opus);

  a_call_->DetachLink(late_leg);
  b_call_->DetachAll();
  harness_->PumpBoth();
}

// A connect attempt's clean start (DetachSessionUnlessActive) runs on the IO strand, where hellos are admitted: a hello
// admitted before it ran — the answerer dialing at the same time as the offerer — keeps its bundle, and the call
// connects on it. Its own call's live bundle is kept whatever phase it is in.
TEST_F(LivePairLegsTest, DetachUnlessActiveKeepsAnAdmittedHello) {
  const std::string session_id = "call-detach-unless-active";
  ByteVector media_key(32, 0x5a);
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks&) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.session_id = session_id;
    params.media_epoch = 1;
    params.offerer = false;
  }));
  std::atomic<bool> a_assoc{false};
  harness_->runtime_a->EnsureAssociation(
      "b", [&](pp::amp::LinkRoe r) { a_assoc.store(static_cast<bool>(r), std::memory_order_release); });
  harness_->PumpUntil([&] { return a_assoc.load(std::memory_order_acquire); }, 2000);
  ASSERT_TRUE(a_assoc.load(std::memory_order_acquire));

  LivePairConnectParams a_params;
  a_params.peer_key = "b";
  a_params.session_id = session_id;
  a_params.media_epoch = 1;
  a_params.media_key = media_key;
  a_params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  a_params.offerer = true;
  auto a_done = std::make_shared<LinkCompletion>();
  ASSERT_TRUE(a_call_->StartLink(a_params, {}, a_done->Fn(), 8000));

  // B has admitted A's hello: its attempt's clean start for the same call leaves the bundle alone.
  harness_->PumpUntil([&] { return b_call_->IsActive(); }, 4000);
  ASSERT_TRUE(b_call_->IsActive());
  b_call_->DetachSessionUnlessActive(session_id);
  b_call_->DetachSessionUnlessActive("call-not-here"); // no bundle: nothing
  harness_->PumpUntil(
      [&] {
        return a_done->finished.load(std::memory_order_acquire) && b_call_->Phase() == LivePairSessionPhase::MediaReady;
      },
      20000);
  ASSERT_TRUE(a_done->result) << a_done->result.error().message;
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);

  // Ready is active too: still kept.
  b_call_->DetachSessionUnlessActive(session_id);
  harness_->PumpBoth();
  EXPECT_EQ(b_call_->Phase(), LivePairSessionPhase::MediaReady);

  a_call_->DetachAll();
  b_call_->DetachAll();
  harness_->PumpBoth();
}

/** B-CONFLICT: while A–B is MediaReady, C's inbound is rejected; after A leaves, C can connect. */
struct AmpTripleMeshHarness {
  std::shared_ptr<pp::adp::VirtualClock> clock;
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_a;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_b;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_c;
  pp::adp::IpEndpoint addr_a;
  pp::adp::IpEndpoint addr_b;
  pp::adp::IpEndpoint addr_c;
  pp::amp::MshIdentity alice;
  pp::amp::MshIdentity bob;
  pp::amp::MshIdentity charlie;
  /** The nodes (Amp's supported node, v8: AmpStack::Create); the runtimes are theirs. */
  std::unique_ptr<pp::amp::AmpStack> stack_a;
  std::unique_ptr<pp::amp::AmpStack> stack_b;
  std::unique_ptr<pp::amp::AmpStack> stack_c;
  pp::amp::AmpRuntime* runtime_a = nullptr;
  pp::amp::AmpRuntime* runtime_b = nullptr;
  pp::amp::AmpRuntime* runtime_c = nullptr;
  std::string peer_id_a;
  std::string peer_id_b;
  std::string peer_id_c;
  std::string ma_a;
  std::string ma_b;
  std::string ma_c;

  static pp::Roe<std::unique_ptr<AmpTripleMeshHarness>> Create() {
    auto harness = std::make_unique<AmpTripleMeshHarness>();
    harness->clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
    harness->hub = pp::adp::MemoryDatagramIo::MakeHub();
    harness->addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
    harness->addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
    harness->addr_c = pp::adp::IpEndpoint::V4(10, 0, 0, 3, 3000);
    harness->io_a = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_a);
    harness->io_b = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_b);
    harness->io_c = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_c);

    auto alice_keys = pp::crypto::MlDsa::GenerateKeyPair();
    auto bob_keys = pp::crypto::MlDsa::GenerateKeyPair();
    auto charlie_keys = pp::crypto::MlDsa::GenerateKeyPair();
    if (!alice_keys || !bob_keys || !charlie_keys) {
      return pp::Error("triple harness: keygen failed");
    }
    harness->alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
    harness->alice.ml_dsa_public_key = std::move(alice_keys->public_key);
    harness->bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
    harness->bob.ml_dsa_public_key = std::move(bob_keys->public_key);
    harness->charlie.ml_dsa_secret_key = std::move(charlie_keys->secret_key);
    harness->charlie.ml_dsa_public_key = std::move(charlie_keys->public_key);

    auto alice_id = mesh::test::DeriveTestPeerId(harness->alice.ml_dsa_public_key);
    auto bob_id = mesh::test::DeriveTestPeerId(harness->bob.ml_dsa_public_key);
    auto charlie_id = mesh::test::DeriveTestPeerId(harness->charlie.ml_dsa_public_key);
    if (!alice_id || !bob_id || !charlie_id) {
      return pp::Error("triple harness: peer id derivation failed");
    }
    harness->peer_id_a = *alice_id;
    harness->peer_id_b = *bob_id;
    harness->peer_id_c = *charlie_id;

    auto stack_a = mesh::test::MakeHarnessStack(harness->io_a, harness->clock, harness->alice, harness->peer_id_a);
    auto stack_b = mesh::test::MakeHarnessStack(harness->io_b, harness->clock, harness->bob, harness->peer_id_b);
    auto stack_c = mesh::test::MakeHarnessStack(harness->io_c, harness->clock, harness->charlie, harness->peer_id_c);
    if (!stack_a || !stack_b || !stack_c) {
      return pp::Error("triple harness: stack failed");
    }
    harness->stack_a = std::move(*stack_a);
    harness->stack_b = std::move(*stack_b);
    harness->stack_c = std::move(*stack_c);
    harness->runtime_a = &harness->stack_a->Runtime();
    harness->runtime_b = &harness->stack_b->Runtime();
    harness->runtime_c = &harness->stack_c->Runtime();
    harness->runtime_b->SetAcceptInbound(true);
    harness->runtime_c->SetAcceptInbound(true);
    harness->runtime_a->Start();
    harness->runtime_b->Start();
    harness->runtime_c->Start();

    auto ma_b = pp::amp::FormatAdpMultiaddr(harness->addr_b, harness->peer_id_b);
    auto ma_a = pp::amp::FormatAdpMultiaddr(harness->addr_a, harness->peer_id_a);
    auto ma_c = pp::amp::FormatAdpMultiaddr(harness->addr_c, harness->peer_id_c);
    if (!ma_b || !ma_a || !ma_c) {
      return pp::Error("triple harness: multiaddr format failed");
    }
    harness->ma_a = *ma_a;
    harness->ma_b = *ma_b;
    harness->ma_c = *ma_c;
    return harness;
  }

  void PumpAll() {
    runtime_a->Pump();
    runtime_b->Pump();
    runtime_c->Pump();
    runtime_a->Tick();
    runtime_b->Tick();
    runtime_c->Tick();
  }

  void PumpUntil(const std::function<bool()>& done, const size_t max_rounds = 500) {
    for (size_t i = 0; i < max_rounds && !done(); ++i) {
      PumpAll();
    }
  }
};

TEST(LivePairLegsTripleTest, SecondInboundRejectedThenEndAndAccept) {
  ASSERT_GE(sodium_init(), 0);
  auto created = AmpTripleMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("b", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("a", harness->ma_a)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("c", harness->ma_c)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_c->RegisterEndpoint("b", harness->ma_b)));

  auto legs_a = MakeLegs(*harness->runtime_a, *harness->clock);
  auto legs_b = MakeLegs(*harness->runtime_b, *harness->clock);
  auto legs_c = MakeLegs(*harness->runtime_c, *harness->clock);
  LivePairLegs& a_call = *legs_a;
  LivePairLegs& b_call = *legs_b;
  LivePairLegs& c_call = *legs_c;
  a_call.Start();
  b_call.Start();
  c_call.Start();

  const ByteVector media_key(32, 0x42);
  std::mutex mu;
  std::condition_variable cv;
  int b_connected = 0;
  int b_audio = 0;

  b_call.SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    params.offerer = false;
    cbs.on_connected = [&] {
      std::lock_guard lock(mu);
      ++b_connected;
      cv.notify_all();
    };
    cbs.on_audio = [&](const std::vector<uint8_t>&) {
      std::lock_guard lock(mu);
      ++b_audio;
      cv.notify_all();
    };
  }));

  LivePairConnectParams ab;
  ab.peer_key = "b";
  ab.session_id = "call-conflict-ab";
  ab.media_key = media_key;
  ab.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  ab.media_epoch = 1;
  ab.offerer = true;
  std::atomic<bool> a_connected{false};
  LivePairCallbacks a_cbs;
  a_cbs.on_connected = [&] {
    a_connected.store(true, std::memory_order_release);
    cv.notify_all();
  };
  LinkCompletion ab_done;
  const LiveLinkId ab_leg = a_call.StartLink(ab, a_cbs, ab_done.Fn(), 5000);
  ASSERT_TRUE(ab_leg);
  harness->PumpUntil(
      [&] { return ab_done.finished.load(std::memory_order_acquire) && b_connected >= 1 && a_connected.load(); }, 2000);
  ASSERT_TRUE(ab_done.result);

  ASSERT_TRUE(a_call.SendAudio(ab_leg, {0xab}, 1, 0));
  harness->PumpUntil([&] { return b_audio >= 1; });
  EXPECT_EQ(a_call.Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(b_call.Phase(), LivePairSessionPhase::MediaReady);

  LivePairConnectParams cb;
  cb.peer_key = "b";
  cb.session_id = "call-conflict-cb";
  cb.media_key = media_key;
  cb.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
  cb.media_epoch = 1;
  cb.offerer = true;
  LinkCompletion cb_busy;
  const LiveLinkId cb_leg = c_call.StartLink(cb, {}, cb_busy.Fn(), 2500);
  ASSERT_TRUE(cb_leg);
  harness->PumpUntil([&] { return cb_busy.finished.load(std::memory_order_acquire); }, 2000);
  ASSERT_FALSE(cb_busy.result) << "second inbound must not take the active session";
  EXPECT_EQ(b_call.Phase(), LivePairSessionPhase::MediaReady);
  EXPECT_EQ(a_call.Phase(), LivePairSessionPhase::MediaReady);

  a_call.HangUpLink(ab_leg); // A leaves: its bye ends B's leg (K014)
  harness->PumpUntil([&] { return b_call.Phase() == LivePairSessionPhase::Idle; }, 2000);
  EXPECT_EQ(b_call.Phase(), LivePairSessionPhase::Idle);

  std::atomic<bool> c_connected{false};
  LivePairCallbacks c_cbs;
  c_cbs.on_connected = [&] {
    c_connected.store(true, std::memory_order_release);
    cv.notify_all();
  };
  LinkCompletion cb_done;
  const LiveLinkId cb_leg2 = c_call.StartLink(cb, c_cbs, cb_done.Fn(), 5000);
  ASSERT_TRUE(cb_leg2);
  harness->PumpUntil(
      [&] { return cb_done.finished.load(std::memory_order_acquire) && b_connected >= 2 && c_connected.load(); }, 2000);
  ASSERT_TRUE(cb_done.result) << "end-and-accept after A left";

  ASSERT_TRUE(c_call.SendAudio(cb_leg2, {0xcb}, 1, 0));
  harness->PumpUntil([&] { return b_audio >= 2; });

  c_call.DetachLink(cb_leg2);
  b_call.DetachAll();
  harness->PumpAll();
  c_call.Stop();
  b_call.Stop();
  a_call.Stop();
}

// The calls read a move's code (CallDirectPath's re-anchor: AlreadyOnLink means the call is on the reached link). A move
// by kind onto the kind the call rides reaches the link it is on: nothing to move, coded so.
TEST_F(LivePairLegsTest, AMoveOntoTheLinkTheCallRidesSaysAlreadyOnLink) {
  const ByteVector media_key(32, 0x2c);
  std::atomic<bool> b_connected{false};
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair";
    params.offerer = false;
    cbs.on_connected = [&] { b_connected.store(true, std::memory_order_release); };
  }));
  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = "call-move-same-link";
  params.media_key = media_key;
  params.frame_context = "frames|pair";
  params.offerer = true;
  LinkCompletion leg_done;
  const LiveLinkId leg = a_call_->StartLink(params, {}, leg_done.Fn(), 5000);
  ASSERT_TRUE(leg);
  leg_done.PumpUntilDone(*harness_);
  ASSERT_TRUE(leg_done.result) << leg_done.result.error().message;
  harness_->PumpUntil([&] { return b_connected.load(std::memory_order_acquire); });
  ASSERT_EQ(a_call_->ActiveLinkKind(), LiveLinkKind::Direct);

  std::atomic<bool> moved{false};
  Roe<void> result = Error("pending");
  a_call_->MigrateLinkToKind(leg, LiveLinkKind::Direct, [&](Roe<void> r) {
    result = std::move(r);
    moved.store(true, std::memory_order_release);
  });
  harness_->PumpUntil([&] { return moved.load(std::memory_order_acquire); });
  ASSERT_TRUE(moved.load(std::memory_order_acquire));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, static_cast<int32_t>(LiveTransportErr::AlreadyOnLink)) << result.error().message;
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady) << "the call stays where it is";

  // No relayed link to the peer: a standby of that kind is refused, and the call is unharmed.
  std::atomic<bool> added{false};
  Roe<void> standby = Error("pending");
  a_call_->AddStandbyLinkOfKind(leg, LiveLinkKind::Relayed, [&](Roe<void> r) {
    standby = std::move(r);
    added.store(true, std::memory_order_release);
  });
  harness_->PumpUntil([&] { return added.load(std::memory_order_acquire); });
  ASSERT_TRUE(added.load(std::memory_order_acquire));
  EXPECT_FALSE(standby);
  EXPECT_FALSE(a_call_->PathState(leg).standby);
  EXPECT_EQ(a_call_->Phase(), LivePairSessionPhase::MediaReady);

  // A leg with no live set refuses at once.
  std::atomic<bool> refused{false};
  a_call_->MigrateLinkToKind(LiveLinkId{9999}, LiveLinkKind::Relayed,
                             [&](Roe<void> r) { refused.store(!r, std::memory_order_release); });
  EXPECT_TRUE(refused.load(std::memory_order_acquire));
}

// A call's own threads (a capture's, the one that shows its figures, the page's) never wait for the io lane's turn: while
// another thread holds it, a frame is posted, the counters read what the lane published, and a leg's start is posted.
TEST_F(LivePairLegsTest, FramesCountersAndAStartNeverWaitForTheLane) {
  auto& runtime = *harness_->runtime_a;
  runtime.PublishLinkState(); // as an app's mesh owner turns it on
  const ByteVector media_key(32, 0x42);
  std::atomic<int> frames{0};
  std::atomic<int> answered{0};
  b_call_->SetInboundHandler(AnswerInline([&](LivePairConnectParams& params, LivePairCallbacks& cbs) {
    params.media_key = media_key;
    params.frame_context = "frames|pair";
    params.media_epoch = 1;
    params.offerer = false;
    cbs.on_connected = [&] { answered.fetch_add(1); };
    cbs.on_audio = [&](const std::vector<uint8_t>&) { frames.fetch_add(1); };
  }));
  LivePairConnectParams params;
  params.peer_key = "b";
  params.session_id = "call-lane-held";
  params.media_epoch = 1;
  params.media_key = media_key;
  params.frame_context = "frames|pair";
  params.offerer = true;

  LinkCompletion started;
  LiveLinkId leg;
  EXPECT_TRUE(mesh::test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return a_call_->StartLink(params, {}, started.Fn(), 5000); }, leg))
      << "StartLink waited for the lane's turn";
  ASSERT_TRUE(leg);
  started.PumpUntilDone(*harness_);
  ASSERT_TRUE(started.result) << started.result.error().message;
  harness_->PumpUntil([&] { return answered.load() == 1; });
  ASSERT_EQ(answered.load(), 1);

  bool sent = false;
  EXPECT_TRUE(mesh::test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return static_cast<bool>(a_call_->SendAudio(leg, {0xde, 0xad}, 1, 0)); }, sent))
      << "a frame waited for the lane's turn";
  EXPECT_TRUE(sent);
  bool available = false;
  EXPECT_TRUE(mesh::test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return a_call_->ActiveLinkCounters().available; }, available))
      << "the counters waited for the lane's turn";
  EXPECT_TRUE(available);
  harness_->PumpUntil([&] { return frames.load() == 1; });
  EXPECT_EQ(frames.load(), 1) << "the frame posted while the lane was held went";
}

// What a live-paths failure reads as at the call: a stale link is the paths' LinkGone (the link went under the open:
// the next attempt dials fresh); the link kinds fold punched into direct.
TEST(LivePairLegsCodesTest, APathsFailureReadsAsTheCallsCode) {
  const auto code = [](const LivePathErr err) {
    return LivePairLegs::FromPaths(LivePathFailure::Of(err, "x")).GetCode();
  };
  EXPECT_EQ(code(LivePathErr::LinkGone), LiveTransportErr::StaleLink);
  EXPECT_EQ(code(LivePathErr::NoAddress), LiveTransportErr::Unreachable);
  EXPECT_EQ(code(LivePathErr::Unreachable), LiveTransportErr::Unreachable);
  EXPECT_EQ(code(LivePathErr::VersionMismatch), LiveTransportErr::Unreachable);
  EXPECT_EQ(code(LivePathErr::Refused), LiveTransportErr::ChannelFailed);
  EXPECT_EQ(code(LivePathErr::RefusedNoHandler), LiveTransportErr::ChannelFailed);
  EXPECT_EQ(code(LivePathErr::Busy), LiveTransportErr::LinkFailed);
  EXPECT_EQ(code(LivePathErr::HandshakeFailed), LiveTransportErr::LinkFailed);
  EXPECT_EQ(code(LivePathErr::Timeout), LiveTransportErr::Timeout);
  EXPECT_EQ(code(LivePathErr::AlreadyOnLink), LiveTransportErr::AlreadyOnLink);
  EXPECT_EQ(code(LivePathErr::Closed), LiveTransportErr::Closed);
  EXPECT_EQ(code(LivePathErr::NotStarted), LiveTransportErr::NotStarted);
  EXPECT_EQ(code(LivePathErr::PeerRefused), LiveTransportErr::Generic);
  EXPECT_EQ(LivePairLegs::KindOf(mesh::PeerLinkKind::Direct), LiveLinkKind::Direct);
  EXPECT_EQ(LivePairLegs::KindOf(mesh::PeerLinkKind::Punched), LiveLinkKind::Direct);
  EXPECT_EQ(LivePairLegs::KindOf(mesh::PeerLinkKind::Relayed), LiveLinkKind::Relayed);
  EXPECT_EQ(LivePairLegs::KindOf(mesh::PeerLinkKind::Unknown), LiveLinkKind::Unknown);
}

} // namespace
} // namespace pp::live
