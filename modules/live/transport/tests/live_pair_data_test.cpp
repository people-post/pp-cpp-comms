#include "live/LiveDataTrack.h"
#include "live/LiveControlCodec.h"
#include "live/transport/LivePathsTransport.h"
#include "live/transport/LivePathPort.h"
#include "live/transport/LivePaths.h"
#include "mesh/testing/mesh_test_harness.h"
#include "mesh/types/MediaChannel.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

std::shared_ptr<LivePaths> PathsOn(pp::amp::AmpRuntime& runtime, const pp::adp::Clock& clock) {
  LivePaths::Options options;
  options.timer_clock = &clock;
  return LivePaths::Create(runtime.Guest(), AmpLivePathPort(runtime.Guest(), LivePathsTransport::Protocol()), options);
}

/**
 * The data track on a 1:1 pair (pp-specs traffic-classes TC009): each end's messages go as data frames on the call's
 * paths, sealed under the call's key; a receiver's `repair` on the pair control has the sender send them again, byte
 * for byte.
 */
class LivePairDataTest : public ::testing::Test {
protected:
  struct Got {
    uint8_t channel = 0;
    uint32_t seq = 0;
    std::vector<uint8_t> payload;
  };

  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    harness_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("a", harness_->ma_a)));
    a_ = std::make_unique<LivePathsTransport>(PathsOn(*harness_->runtime_a, *harness_->clock),
                                              harness_->runtime_a->Guest(), *harness_->clock);
    b_ = std::make_unique<LivePathsTransport>(PathsOn(*harness_->runtime_b, *harness_->clock),
                                              harness_->runtime_b->Guest(), *harness_->clock);
    a_->Start();
    b_->Start();
    b_->SetInboundHandler(AnswerInline([this](LivePairConnectParams& params, LivePairCallbacks& cbs) {
      params.media_key = key_;
      params.frame_context = "frames|pair";
      params.media_epoch = 1;
      params.offerer = false;
      cbs.on_connected = [this] { b_connected_.store(true, std::memory_order_release); };
      cbs.on_note = [this](const std::vector<uint8_t>& note) {
        std::lock_guard lock(mu_);
        notes_at_b_.emplace_back(note.begin(), note.end());
      };
      cbs.on_media = [this](const uint8_t channel, const LiveFrameInfo& info, const std::vector<uint8_t>& payload) {
        if (mesh::IsDataChannel(channel)) {
          std::lock_guard lock(mu_);
          at_b_.push_back(Got{channel, info.seq, payload});
        }
      };
    }));
    LivePairConnectParams params;
    params.peer_key = "b";
    params.session_id = "call-data";
    params.media_epoch = 1;
    params.media_key = key_;
    params.frame_context = "frames|pair";
    params.offerer = true;
    std::optional<bool> ok;
    a_->ConnectAsync(params, {}, [&ok](LiveTransportRoe r) { ok = static_cast<bool>(r); }, 5000);
    harness_->PumpUntil([&] { return ok.has_value() && b_connected_.load(std::memory_order_acquire); });
    ASSERT_TRUE(ok.value_or(false));
    ASSERT_EQ(b_->Phase(), LivePairSessionPhase::MediaReady);
  }

  void TearDown() override {
    a_->Stop();
    b_->Stop();
    a_.reset();
    b_.reset();
    harness_.reset();
  }

  size_t AtB() {
    std::lock_guard lock(mu_);
    return at_b_.size();
  }

  const ByteVector key_ = ByteVector(32, 0x5d);
  std::unique_ptr<mesh::test::AmpMeshHarness> harness_;
  std::unique_ptr<LivePathsTransport> a_;
  std::unique_ptr<LivePathsTransport> b_;
  std::atomic<bool> b_connected_{false};
  std::mutex mu_;
  std::vector<Got> at_b_;
  std::vector<std::string> notes_at_b_;
};

// V070 3: a note goes on the pair's control channel sealed under the call's key and comes out opened, once; a note for
// another call, or over the size, is refused at the sender.
TEST_F(LivePairDataTest, ANoteArrivesOpenedUnderTheCallsKey) {
  const std::string text = R"({"v":1,"type":"call_accept","detail":"{}"})";
  ASSERT_TRUE(a_->SendNote("call-data", std::vector<uint8_t>(text.begin(), text.end())));
  EXPECT_FALSE(a_->SendNote("another-call", {1}));
  EXPECT_FALSE(a_->SendNote("call-data", std::vector<uint8_t>(kLiveNoteMaxBytes + 1, 0)));
  harness_->PumpUntil([&] {
    std::lock_guard lock(mu_);
    return !notes_at_b_.empty();
  });
  for (int i = 0; i < 10; ++i) {
    harness_->PumpBoth();
  }
  std::lock_guard lock(mu_);
  ASSERT_EQ(notes_at_b_.size(), 1u);
  EXPECT_EQ(notes_at_b_[0], text);
  EXPECT_TRUE(at_b_.empty()) << "a note is no data frame";
}

TEST_F(LivePairDataTest, MessagesArriveAndALostOneIsSentAgainWhenAsked) {
  const auto send = [&](const std::string& text) {
    ASSERT_TRUE(a_->SendData(4, 1000, std::vector<uint8_t>(text.begin(), text.end())));
  };
  send("one");
  harness_->PumpUntil([&] { return AtB() >= 1; });
  harness_->io_a->SetDropRate(1.0); // "two" is lost on the way
  send("two");
  for (int i = 0; i < 5; ++i) {
    harness_->PumpBoth();
  }
  harness_->io_a->SetDropRate(0.0);
  send("three");
  harness_->PumpUntil([&] { return AtB() >= 2; });
  {
    std::lock_guard lock(mu_);
    ASSERT_EQ(at_b_.size(), 2u);
    EXPECT_EQ(at_b_[0].channel, mesh::DataChannel(4));
    EXPECT_EQ(at_b_[0].seq, 1u);
    EXPECT_EQ(at_b_[1].seq, 3u) << "2 never came";
    const auto first = DecodeLiveDataPayload(at_b_[0].payload);
    ASSERT_TRUE(first.has_value()) << "opened under the call's key: the lifetime, then the message";
    EXPECT_EQ(first->lifetime_ms, 1000);
    EXPECT_EQ(std::string(first->message.begin(), first->message.end()), "one");
  }
  ASSERT_TRUE(b_->AskData(4, {2, 7})); // 7 was never sent
  harness_->PumpUntil([&] { return AtB() >= 3; });
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }
  std::lock_guard lock(mu_);
  ASSERT_EQ(at_b_.size(), 3u) << "2 again, and nothing for 7";
  EXPECT_EQ(at_b_[2].seq, 2u);
  const auto two = DecodeLiveDataPayload(at_b_[2].payload);
  ASSERT_TRUE(two.has_value());
  EXPECT_EQ(std::string(two->message.begin(), two->message.end()), "two");
}

// A lost last message shows the receiver no gap: the sender sends it once more when nothing follows.
TEST_F(LivePairDataTest, ALostLastMessageGoesOnceMoreWhenNothingFollows) {
  harness_->io_a->SetDropRate(1.0);
  ASSERT_TRUE(a_->SendData(0, 5000, std::vector<uint8_t>{'x'}));
  for (int i = 0; i < 5; ++i) {
    harness_->PumpBoth();
  }
  harness_->io_a->SetDropRate(0.0);
  EXPECT_EQ(AtB(), 0u);
  ASSERT_TRUE(a_->DataDueInMs().has_value());
  harness_->clock->Advance(200);
  a_->StepData();
  harness_->PumpUntil([&] { return AtB() >= 1; });
  std::lock_guard lock(mu_);
  ASSERT_EQ(at_b_.size(), 1u);
  EXPECT_EQ(at_b_[0].seq, 1u);
}

// A peer before the data track reads a repair as a message it does not know, and ignores it (the wire stays the
// released one for it).
// V070 3: a note is `note` with its sealed frame; a peer before it reads it as Unknown and ignores it.
TEST(LivePairDataCodecTest, ANoteRoundTrips) {
  EXPECT_EQ(EncodeLiveNote("AAEC"), R"({"v":1,"type":"note","sealed":"AAEC"})");
  const auto note = DecodeLiveControl(EncodeLiveNote("AAEC"));
  ASSERT_TRUE(note.has_value());
  EXPECT_EQ(note->type, LiveControlType::Note);
  EXPECT_EQ(note->sealed, "AAEC");
}

TEST(LivePairDataCodecTest, ARepairRoundTripsAndReadsAsUnknownWithoutItsType) {
  const auto repair = DecodeLiveControl(EncodeLiveRepair(3, {5, 6}));
  ASSERT_TRUE(repair.has_value());
  EXPECT_EQ(repair->type, LiveControlType::Repair);
  EXPECT_EQ(repair->data_channel, 3);
  EXPECT_EQ(repair->seqs, (std::vector<uint32_t>{5, 6}));
  EXPECT_EQ(EncodeLiveRepair(3, {5, 6}), R"({"v":1,"type":"repair","channel":3,"seqs":[5,6]})");
  const auto other = DecodeLiveControl(R"({"v":1,"type":"something_new","seqs":[1]})");
  ASSERT_TRUE(other.has_value());
  EXPECT_EQ(other->type, LiveControlType::Unknown);
}

} // namespace
} // namespace pp::live
