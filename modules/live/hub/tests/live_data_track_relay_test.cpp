#include "live/hub/LiveFrameChannel.h"
#include "live/testing/FakeSessionEngine.h"
#include "live/testing/LiveManualClock.h"

#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/types/MediaChannel.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using live_testing::FakeSessionEngine;

const std::string kContext = "call-media-sfu|call:data";

/**
 * The data track on a relay seat (pp-specs traffic-classes TC009): the frame channel seals, numbers and keeps this
 * device's messages and sends them again when the relay asks; the others' data frames go to the session's data track,
 * never to the engine; the track's asks go to the relay.
 */
class LiveDataTrackRelayTest : public ::testing::Test {
protected:
  void SetUp() override {
    channel_ = std::make_shared<LiveFrameChannel>(
        "call:data", kContext, std::make_shared<LiveEngineHandle>("call:data", engine_), nullptr, clock_);
    keys_->Install(1, key_, clock_.NowMs());
    channel_->MakeLive(keys_);
    channel_->SetLocalStreamId(5);
    channel_->AddRemoteStream(11);
    plane_->Enable(2);
    plane_->SetHandlers([this](const LiveDataMessage& m) { got_.push_back(m); },
                        [this](const LiveDataLoss& l) { lost_.push_back(l); });
    port_ = std::make_shared<LiveSendPort>(
        [this](const mesh::MediaDataFrame& frame) {
          sent_.push_back(mesh::EncodeMediaDataFrame(frame));
          return true;
        },
        [this](const uint32_t stream, const uint16_t channel, const std::vector<uint32_t>& seqs) {
          asked_.push_back({stream, channel, seqs});
          return true;
        },
        [this](LiveSendPort::RepairHandler handler) { relay_asks_ = std::move(handler); });
    channel_->SetSendPort(port_);
    channel_->SetDataPlane(plane_);
    sink_ = channel_->MakeFrameSink(keys_, std::make_shared<std::atomic<bool>>(true));
  }

  /** Stream 11's data frame on channel 2, as its publisher sealed it. */
  mesh::MediaDataFrame From11(const uint32_t seq, const std::string& text, const uint16_t lifetime_ms = 500) {
    mesh::MediaDataFrame frame;
    frame.stream_id = 11;
    frame.channel_id = mesh::DataChannel(2);
    frame.channel_type = mesh::MediaChannelTypeFor(frame.channel_id);
    frame.seq = seq;
    frame.instance = 0xBB;
    const std::vector<uint8_t> message(text.begin(), text.end());
    EXPECT_TRUE(mesh::SealMediaFrame(key_, kContext, 1, frame, EncodeLiveDataPayload(lifetime_ms, message)));
    return frame;
  }

  struct Asked {
    uint32_t stream;
    uint16_t channel;
    std::vector<uint32_t> seqs;
  };

  live_testing::LiveManualClock clock_{10'000};
  FakeSessionEngine engine_;
  ByteVector key_ = ByteVector(32, 0x22);
  std::shared_ptr<LiveKeyRing> keys_ = std::make_shared<LiveKeyRing>();
  std::shared_ptr<LiveDataPlane> plane_ = std::make_shared<LiveDataPlane>();
  std::shared_ptr<LiveFrameChannel> channel_;
  std::shared_ptr<LiveSendPort> port_;
  std::function<void(mesh::MediaDataFrame)> sink_;
  LiveSendPort::RepairHandler relay_asks_;
  std::vector<std::vector<uint8_t>> sent_;
  std::vector<Asked> asked_;
  std::vector<LiveDataMessage> got_;
  std::vector<LiveDataLoss> lost_;
};

TEST_F(LiveDataTrackRelayTest, AMessageIsSealedNumberedAndSentAgainByteForByteWhenAsked) {
  for (const char* text : {"a", "bb", "ccc"}) {
    const std::string s(text);
    ASSERT_TRUE(channel_->SendData(2, 800, std::vector<uint8_t>(s.begin(), s.end())));
  }
  ASSERT_EQ(sent_.size(), 3u);
  for (uint32_t i = 0; i < 3; ++i) {
    auto frame = mesh::DecodeMediaDataFrame(sent_[i]);
    ASSERT_TRUE(static_cast<bool>(frame));
    EXPECT_EQ(frame->stream_id, 5u);
    EXPECT_EQ(frame->channel_id, mesh::DataChannel(2));
    EXPECT_EQ(frame->channel_type, mesh::MediaChannelType::Forward);
    EXPECT_EQ(frame->seq, i + 1) << "one more per message";
    auto plain = mesh::OpenMediaFrame(key_, kContext, 1, *frame);
    ASSERT_TRUE(static_cast<bool>(plain));
    const auto payload = DecodeLiveDataPayload(*plain);
    ASSERT_TRUE(payload.has_value());
    EXPECT_EQ(payload->lifetime_ms, 800);
    EXPECT_EQ(payload->message.size(), i + 1);
  }
  ASSERT_TRUE(relay_asks_) << "the relay's asks reach the channel";
  relay_asks_(mesh::DataChannel(2), {2, 9});
  ASSERT_EQ(sent_.size(), 4u) << "2 again; 9 was never sent";
  EXPECT_EQ(sent_[3], sent_[1]) << "as it was sealed (never sealed again: the nonce is the seq's)";
  clock_.Advance(801);
  relay_asks_(mesh::DataChannel(2), {3});
  EXPECT_EQ(sent_.size(), 4u) << "past its lifetime: not kept";
}

TEST_F(LiveDataTrackRelayTest, DataFramesGoToTheTrackNotTheEngineAndSayTheirSenderIsThere) {
  sink_(From11(1, "hello"));
  ASSERT_EQ(got_.size(), 1u);
  EXPECT_EQ(got_[0].stream_id, 11u);
  EXPECT_EQ(got_[0].channel, 2);
  EXPECT_EQ(std::string(got_[0].message.begin(), got_[0].message.end()), "hello");
  EXPECT_TRUE(engine_.Inbound().empty()) << "never the engine's";
  const int64_t heard_at = clock_.NowMs();
  EXPECT_EQ(channel_->LastFreshFrameMs(11), heard_at) << "a participant sending only data is heard (V067)";
  clock_.Advance(500);
  sink_(From11(1, "hello"));
  EXPECT_EQ(got_.size(), 1u) << "a duplicate is not handed over again";
  EXPECT_EQ(channel_->LastFreshFrameMs(11), heard_at) << "nor heard again: the relay could repeat it";
  channel_->DropRemoteStream(11);
  sink_(From11(2, "after"));
  EXPECT_EQ(got_.size(), 1u) << "a stream let go: nothing of it";
}

TEST_F(LiveDataTrackRelayTest, AGapIsAskedOfTheRelayAndGivenUpAtItsLifetime) {
  sink_(From11(1, "one", 300));
  sink_(From11(3, "three", 300)); // 2 missing
  ASSERT_EQ(got_.size(), 2u) << "3 handed over at once, not held for 2";
  clock_.Advance(30);
  auto asks = plane_->Tick(clock_.NowMs());
  channel_->StepData(asks.relay);
  ASSERT_EQ(asked_.size(), 1u);
  EXPECT_EQ(asked_[0].stream, 11u);
  EXPECT_EQ(asked_[0].channel, mesh::DataChannel(2));
  EXPECT_EQ(asked_[0].seqs, std::vector<uint32_t>{2});
  clock_.Advance(300);
  asks = plane_->Tick(clock_.NowMs());
  ASSERT_EQ(lost_.size(), 1u);
  EXPECT_EQ(lost_[0].seq, 2u);
  EXPECT_EQ(lost_[0].stream_id, 11u);
}

TEST_F(LiveDataTrackRelayTest, TheLastMessageGoesOnceMoreWhenNothingFollows) {
  const std::vector<uint8_t> message{'z'};
  ASSERT_TRUE(channel_->SendData(2, 2000, message));
  ASSERT_EQ(sent_.size(), 1u);
  ASSERT_TRUE(channel_->DataDueInMs().has_value());
  clock_.Advance(100);
  channel_->StepData({});
  ASSERT_EQ(sent_.size(), 2u);
  EXPECT_EQ(sent_[1], sent_[0]);
  clock_.Advance(500);
  channel_->StepData({});
  EXPECT_EQ(sent_.size(), 2u) << "once";
}

TEST_F(LiveDataTrackRelayTest, NoKeyOrTooLongNothingIsSent) {
  EXPECT_FALSE(channel_->SendData(2, 500, std::vector<uint8_t>(kLiveDataMaxMessageBytes + 1)));
  EXPECT_FALSE(channel_->SendData(2, 0, std::vector<uint8_t>{1}));
  EXPECT_FALSE(channel_->SendData(16, 500, std::vector<uint8_t>{1}));
  auto other = std::make_shared<LiveFrameChannel>(
      "call:data", kContext, std::make_shared<LiveEngineHandle>("call:data", engine_), port_, clock_);
  other->SetLocalStreamId(5);
  EXPECT_FALSE(other->SendData(2, 500, std::vector<uint8_t>{1})) << "no live ring: never sent in clear";
  EXPECT_TRUE(sent_.empty());
}

} // namespace
} // namespace pp::live
